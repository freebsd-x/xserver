#include <algorithm>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "xserver/wire_string.h"
#include "xserver/fetch_broker.h"
#include "xserver/desktop_services.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/consent_broker.h"
#include "xserver/fetch_policy.h"
#include "xserver/ipc_socket.h"
#include "xserver/peer_identity.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <unordered_map>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/capsicum.h>
#include <sys/socket.h>

namespace fbx::xserver {
namespace {

constexpr const char* kName = "com.freebsdx.Fetch";
constexpr size_t kMaxPending = 256;   // relayed requests awaiting xfetch

struct Pending {
    std::weak_ptr<IpcSocket> client;  // weak: the app may be gone (and its fd reused) by reply time
    uint32_t                 txn;     // the app's own transaction id
    // Set instead of client for the compositor's own requests (fetchBlocking).
    std::shared_ptr<std::promise<std::pair<shared::FetchReply, UniqueFd>>> internal;
};

std::mutex                            g_mu;
std::weak_ptr<IpcSocket>              g_provider;
std::unordered_map<uint32_t, Pending> g_pending;   // keyed by the id we gave xfetch
uint32_t                              g_next_id = 1;
std::thread::id                       g_loop_thread;   // where replies are handled (set on registration)

// Each browser process is one site's: the first it asks cookies for. A page's scripts
// run in that process, so if one of them got hold of it, asking for another site's
// address with cookies must not bring back what that site shows its user. Cookies for
// any other site are left off; a link to another site opens in a new process.
// (A sandboxed process can't open a second connection: this one is all it has.)
// A browsing process: the site its cookies are for, whichever of its connections asks
// (its fetches have one of their own, apart from its window's: they needn't wait for
// its UI thread), so that none of them can be for another site.
struct WebClient {
    std::vector<std::weak_ptr<IpcSocket>> sockets;   // its connections (a reused pid is someone else)
    std::string                           site;
    bool                                  handed_off = false;   // once: then it's on its way out
};
std::unordered_map<uint64_t, WebClient> g_web_clients;   // by process id (else by connection)

WebClient& webClientLocked(const std::shared_ptr<IpcSocket>& c) {
    const auto alive = [](const WebClient& w) {
        return std::any_of(w.sockets.begin(), w.sockets.end(), [](const auto& s) { return !s.expired(); });
    };
    if (g_web_clients.size() >= 256) std::erase_if(g_web_clients, [&](const auto& e) { return !alive(e.second); });
    const pid_t pid = peer::pid(c->fd());
    const uint64_t key = pid > 0 ? static_cast<uint64_t>(pid) : (uint64_t{1} << 63) | reinterpret_cast<uintptr_t>(c.get());
    WebClient& w = g_web_clients[key];
    const bool mine = std::any_of(w.sockets.begin(), w.sockets.end(), [&](const auto& s) { return s.lock() == c; });
    if (!mine) {
        if (!alive(w)) w = WebClient{};   // a process gone, its pid someone else's now
        std::erase_if(w.sockets, [](const auto& s) { return s.expired(); });
        if (w.sockets.size() < 8) w.sockets.push_back(c);
    }
    return w;
}

void replyTo(const std::shared_ptr<IpcSocket>& c, uint32_t txn, const shared::FetchReply& r, int fd = -1) {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    m.transaction_id_ = txn;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::Get);
    std::memcpy(m.payload_, &r, sizeof(r));
    (void)c->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd);
}

void fail(const std::shared_ptr<IpcSocket>& c, uint32_t txn, shared::FetchStatus st) {
    shared::FetchReply r{};
    r.status_ = static_cast<int32_t>(st);
    replyTo(c, txn, r);
}

// Answer everything still waiting on a provider that's gone or was replaced.
void failAllPendingLocked() {
    for (auto& [id, p] : g_pending) {
        if (p.internal) {
            shared::FetchReply r{};
            r.status_ = static_cast<int32_t>(shared::FetchStatus::Unavailable);
            p.internal->set_value({r, UniqueFd{}});
        } else if (auto c = p.client.lock()) {
            fail(c, p.txn, shared::FetchStatus::Unavailable);
        }
    }
    g_pending.clear();
}

// ── Direct connections ──────────────────────────────────────────────────────

std::atomic<int> g_connecting{0};
constexpr int kMaxConnecting = 8;
constexpr int kConnectTimeoutMs = 15000;

void replyConnect(const std::shared_ptr<IpcSocket>& c, uint32_t txn, shared::FetchStatus st,
                  const std::string& error = {}, int fd = -1) {
    shared::NetConnectReply r{};
    r.status_ = static_cast<int32_t>(st);
    std::strncpy(r.error_, error.c_str(), sizeof(r.error_) - 1);
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    m.transaction_id_ = txn;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::Connect);
    std::memcpy(m.payload_, &r, sizeof(r));
    (void)c->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd);
}

// Tests talk to a server on an unprivileged port. Headless sessions only, so it
// can't widen what a real desktop allows.
bool g_test_ports_allowed = false;

bool testPortAllowed(uint16_t port) {
    if (!g_test_ports_allowed) return false;
    const char* ports = std::getenv("FBX_TEST_CONNECT_PORTS");
    if (!ports) return false;
    const std::string list = std::string(",") + ports + ",";
    return list.find("," + std::to_string(port) + ",") != std::string::npos;
}

// `public_only`: skip addresses on this machine or the local network (and say so
// if those were all there were).
UniqueFd connectTo(const std::string& host, uint16_t port, std::string& error, bool public_only = false) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found); rc != 0) {
        error = std::string("can't find ") + host + ": " + ::gai_strerror(rc);
        return {};
    }
    UniqueFd result;
    for (addrinfo* a = found; a && !result; a = a->ai_next) {
        if (public_only && fetch_policy::isPrivateAddress(a->ai_addr)) {
            error = host + " leads to this computer or the local network, which the server agreed to doesn't cover";
            continue;
        }
        UniqueFd s(::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol));
        if (!s) { error = std::strerror(errno); continue; }
        int rc = ::connect(s.get(), a->ai_addr, a->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            pollfd p{s.get(), POLLOUT, 0};
            rc = ::poll(&p, 1, kConnectTimeoutMs);
            if (rc == 0) { error = "the connection timed out"; continue; }
            int so = 0;
            socklen_t len = sizeof(so);
            (void)::getsockopt(s.get(), SOL_SOCKET, SO_ERROR, &so, &len);
            errno = so;
            rc = (rc > 0 && so == 0) ? 0 : -1;
        }
        if (rc != 0) { error = std::strerror(errno); continue; }
        result = std::move(s);
    }
    ::freeaddrinfo(found);
    if (!result) return {};
    // A connection, not a way to make others: it can't connect, bind or listen.
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_READ, CAP_WRITE, CAP_EVENT, CAP_FCNTL, CAP_FSTAT, CAP_GETPEERNAME,
                    CAP_GETSOCKNAME, CAP_GETSOCKOPT, CAP_SETSOCKOPT, CAP_SHUTDOWN);
    (void)cap_rights_limit(result.get(), &rights);
    return result;
}

void handleConnect(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) {
    shared::NetConnectRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    req.host_[sizeof(req.host_) - 1] = '\0';
    const std::string host = wireString(req.host_);
    const uint16_t port = req.port_;
    const std::string app = verifiedAppId(client->fd());
    bool permitted = !app.empty() && (fetch_policy::mayConnect(app, port) || (app == "com.freebsdx.mail" && testPortAllowed(port)));
    bool public_only = false;   // Mail's server may be on the local network
    const char* why = "that port isn't allowed";
    if (!permitted && !app.empty()) {
        // An app that connects where the user chose: to a server the user agreed to.
        for (const auto& a : installedApps()) {
            if (a.id != app || !a.user_servers) continue;
            const std::string entry = fetch_policy::serverEntry(host, port);
            if (entry.empty()) { why = "that server address or port isn't allowed"; break; }
            const bool decided = AppSandboxService::decided(app, PermissionStore::Net);
            if (decided && !AppSandboxService::isAllowed(app, PermissionStore::Net)) {
                why = "network access for this app is turned off (Settings, Privacy)";
                break;
            }
            if (!fetch_policy::hasServer(AppSandboxService::allowedServers(app), entry)) {
                consent::hold(app, a.name, PermissionStore::Net, client, msg, entry);   // asked; the answer replays it
                return;
            }
            permitted = true;
            public_only = !fetch_policy::serverMayBePrivate(host);
            break;
        }
    }
    if (!permitted) {
        std::cerr << "[Fetch] DENIED: " << (app.empty() ? "unknown app" : app) << " connecting to " << host << ":" << port << "\n";
        replyConnect(client, msg.transaction_id_, shared::FetchStatus::Denied, why);
        return;
    }
    if (host.empty()) {
        replyConnect(client, msg.transaction_id_, shared::FetchStatus::BadRequest, "no server name");
        return;
    }
    if (g_connecting.fetch_add(1) >= kMaxConnecting) {
        g_connecting.fetch_sub(1);
        replyConnect(client, msg.transaction_id_, shared::FetchStatus::Unavailable, "too many connections at once");
        return;
    }
    // Name lookup and connecting can take seconds: not on the compositor's thread.
    std::thread([weak = std::weak_ptr<IpcSocket>(client), txn = msg.transaction_id_, host, port, public_only] {
        std::string error;
        UniqueFd s = connectTo(host, port, error, public_only);
        if (auto c = weak.lock()) {
            if (s) replyConnect(c, txn, shared::FetchStatus::Ok, {}, s.get());
            else replyConnect(c, txn, shared::FetchStatus::NetworkError, error);
        }
        g_connecting.fetch_sub(1);
    }).detach();
}

// ── Handing browsing on to a new process ────────────────────────────────────
// A link to another site: the browser asks for a new process to go there, and we have
// the shell start one with a token only it is told (the shell launches; no app hears).
struct Handoff {
    std::string              state;   // the browser's own: where to go, its history
    std::weak_ptr<IpcSocket> from;
    uint32_t                 txn;     // answered once a new process has it
    std::chrono::steady_clock::time_point made;
    bool                     tab = false;   // a new tab, the old one staying
    bool                     behind = false;   // (and still in front: kTabBehind)
};
std::unordered_map<std::string, Handoff> g_handoffs;
constexpr size_t kMaxHandoffs = 8;
constexpr auto kHandoffLife = std::chrono::seconds(30);
constexpr size_t kMaxHandoffState = 256 * 1024;
std::function<bool(const shared::XBusMessage&)> g_launcher;   // to the shell
std::function<void(const IpcSocket*, const IpcSocket*)> g_placer;

// Tabs, a process each. A group is the Browser windows shown in one place, one at
// a time, in their order.
std::vector<std::vector<std::weak_ptr<IpcSocket>>> g_groups;
std::function<void(const IpcSocket*, const IpcSocket*, std::chrono::steady_clock::time_point)> g_shower;
std::function<std::string(const IpcSocket*)> g_titler;

std::vector<std::weak_ptr<IpcSocket>>* groupOfLocked(const IpcSocket* c) {
    for (auto& g : g_groups) std::erase_if(g, [](const std::weak_ptr<IpcSocket>& w) { return w.expired(); });
    std::erase_if(g_groups, [](const auto& g) { return g.empty(); });
    for (auto& g : g_groups)
        for (const auto& w : g)
            if (w.lock().get() == c) return &g;
    return nullptr;
}
size_t indexInGroup(const std::vector<std::weak_ptr<IpcSocket>>& g, const IpcSocket* c) {
    for (size_t i = 0; i < g.size(); ++i)
        if (g[i].lock().get() == c) return i;
    return g.size();
}

void expireHandoffsLocked() {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(g_handoffs, [now](const auto& e) {
        if (now - e.second.made < kHandoffLife) return false;
        if (auto c = e.second.from.lock()) fail(c, e.second.txn, shared::FetchStatus::Unavailable);
        return true;
    });
}

std::string newToken() {
    uint8_t bytes[16];
    arc4random_buf(bytes, sizeof(bytes));
    std::string out;
    for (uint8_t b : bytes) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}

uint32_t nextIdLocked() {
    uint32_t id = g_next_id++;
    return id ? id : g_next_id++;
}

}  // namespace

void FetchBroker::allowTestPorts() noexcept { g_test_ports_allowed = true; }

void FetchBroker::onTabs(std::function<void(const IpcSocket*, const IpcSocket*, std::chrono::steady_clock::time_point)> shower,
                         std::function<std::string(const IpcSocket*)> titler) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    g_shower = std::move(shower);
    g_titler = std::move(titler);
}

void FetchBroker::onHandoff(std::function<bool(const shared::XBusMessage&)> launcher,
                            std::function<void(const IpcSocket* from, const IpcSocket* to)> placer) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    g_launcher = std::move(launcher);
    g_placer = std::move(placer);
}

namespace {

// A long address from a client's descriptor: an ordinary memory object of a sane size,
// not a pipe that would leave the compositor waiting.
bool readLongUrl(int fd, std::string& out, size_t limit = fetch_policy::kWebMaxUrl) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<size_t>(st.st_size) >= limit)
        return false;
    out.resize(static_cast<size_t>(st.st_size));
    const ssize_t got = ::pread(fd, out.data(), out.size(), 0);
    return got == st.st_size;
}

UniqueFd textFd(const std::string& text) {
    UniqueFd fd(shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd || ::ftruncate(fd.get(), static_cast<off_t>(text.size())) != 0) return {};
    void* map = ::mmap(nullptr, text.size(), PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (map == MAP_FAILED) return {};
    std::memcpy(map, text.data(), text.size());
    ::munmap(map, text.size());
    return fd;
}

}  // namespace

void FetchBroker::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                 const shared::XBusMessage& msg, UniqueFd& fd) noexcept {
    using O = shared::FetchOpcode;
    if (static_cast<O>(msg.opcode_) == O::Connect) {
        handleConnect(client, msg);
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    switch (static_cast<O>(msg.opcode_)) {
    case O::ProviderRegister:
        // Only the real xfetch binary may serve fetches (by executable, like
        // the shell's trust check) — anything else could read every app's
        // requests and answer them with whatever it liked.
        if (!peer::isOneOf(client->fd(), {"xfetch"})) {
            std::cerr << "[Fetch] DENIED: provider registration from " << peer::executable(client->fd()) << "\n";
            return;
        }
        failAllPendingLocked();
        g_provider = client;
        g_loop_thread = std::this_thread::get_id();
        std::cout << "[Fetch] xfetch registered\n";
        return;

    case O::ProviderReply: {
        if (client != g_provider.lock()) return;   // only the registered provider answers
        auto it = g_pending.find(msg.transaction_id_);
        if (it == g_pending.end()) return;
        Pending p = it->second;
        g_pending.erase(it);
        shared::FetchReply r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        if (p.internal) {   // a compositor service waiting in fetchBlocking reads the body itself
            p.internal->set_value({r, std::move(fd)});
            return;
        }
        auto c = p.client.lock();
        if (!c) return;
        replyTo(c, p.txn, r, fd ? fd.get() : -1);
        return;
    }

    case O::Handoff:
    case O::TabOpen: {
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        expireHandoffsLocked();
        const bool tab = static_cast<O>(msg.opcode_) == O::TabOpen;
        WebClient& w = webClientLocked(client);
        std::string state;
        if ((w.handed_off && !tab) || g_handoffs.size() >= kMaxHandoffs || !readLongUrl(fd.get(), state, kMaxHandoffState)) {
            fail(client, msg.transaction_id_, w.handed_off ? shared::FetchStatus::Denied : shared::FetchStatus::Unavailable);
            return;
        }
        const std::string token = newToken();
        shared::XBusMessage launch{};
        launch.magic_ = shared::XBUS_MAGIC;
        std::strncpy(launch.service_name_, "com.freebsdx.Shell", sizeof(launch.service_name_) - 1);
        launch.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::LaunchWithFile);
        shared::ShellLaunchRequest req{};
        std::strncpy(req.app_id_, "com.freebsdx.browser", sizeof(req.app_id_) - 1);
        std::snprintf(req.file_path_, sizeof(req.file_path_), "xweb-handoff:%s", token.c_str());
        std::memcpy(launch.payload_, &req, sizeof(req));
        if (!g_launcher || !g_launcher(launch)) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        if (!tab) w.handed_off = true;
        shared::FetchRequest asked{};
        std::memcpy(&asked, msg.payload_, sizeof(asked));
        g_handoffs[token] = {std::move(state), client, msg.transaction_id_, std::chrono::steady_clock::now(), tab,
                             tab && (asked.flags_ & shared::kTabBehind) != 0};
        return;
    }

    case O::TabShow: {
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        auto* g = groupOfLocked(client.get());
        std::shared_ptr<IpcSocket> to = g && req.flags_ < g->size() ? (*g)[req.flags_].lock() : nullptr;
        if (!to) {
            fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
            return;
        }
        if (to != client && g_shower) g_shower(client.get(), to.get(), std::chrono::steady_clock::now());
        fail(client, msg.transaction_id_, shared::FetchStatus::Ok);
        return;
    }

    case O::TabMove: {
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        auto* g = groupOfLocked(client.get());
        const size_t from = req.flags_ >> 16, to = req.flags_ & 0xffff;
        if (!g || from >= g->size() || to >= g->size()) {
            fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
            return;
        }
        auto moved = (*g)[from];
        g->erase(g->begin() + static_cast<std::ptrdiff_t>(from));
        g->insert(g->begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
        fail(client, msg.transaction_id_, shared::FetchStatus::Ok);
        return;
    }

    case O::TabList: {
        auto* g = groupOfLocked(client.get());
        std::string text;
        if (!g) {
            text = "0\n" + (g_titler ? g_titler(client.get()) : std::string{}) + "\n";
        } else {
            text = std::to_string(indexInGroup(*g, client.get())) + "\n";
            for (const auto& w : *g)
                if (auto s = w.lock()) {
                    std::string title = g_titler ? g_titler(s.get()) : std::string{};
                    std::replace(title.begin(), title.end(), '\n', ' ');
                    text += title + "\n";
                }
        }
        UniqueFd out = textFd(text);
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(out ? shared::FetchStatus::Ok : shared::FetchStatus::Unavailable);
        r.size_ = text.size();
        replyTo(client, msg.transaction_id_, r, out ? out.get() : -1);
        return;
    }

    case O::TakeHandoff: {
        expireHandoffsLocked();
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.url_[sizeof(req.url_) - 1] = '\0';
        auto it = g_handoffs.find(req.url_);
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"}) || it == g_handoffs.end() || it->second.from.lock() == client) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        Handoff h = std::move(it->second);
        g_handoffs.erase(it);
        UniqueFd state = textFd(h.state);
        if (!state) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            if (auto from = h.from.lock()) fail(from, h.txn, shared::FetchStatus::Unavailable);
            return;
        }
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
        r.size_ = h.state.size();
        replyTo(client, msg.transaction_id_, r, state.get());
        if (auto from = h.from.lock(); from && h.tab) {
            // The new tab goes right after the one it was opened from.
            auto* g = groupOfLocked(from.get());
            if (!g) g = &g_groups.emplace_back(std::vector<std::weak_ptr<IpcSocket>>{from});
            g->insert(g->begin() + static_cast<std::ptrdiff_t>(indexInGroup(*g, from.get()) + 1), client);
            if (g_shower) {
                g_shower(from.get(), client.get(), h.made);   // (in its place, the same size)
                if (h.behind) g_shower(client.get(), from.get(), h.made);   // and the old one back in front
            }
            shared::FetchReply done{};
            done.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
            replyTo(from, h.txn, done);
        } else if (auto from = h.from.lock()) {
            // A tab going on to another site stays the same tab.
            if (auto* g = groupOfLocked(from.get())) (*g)[indexInGroup(*g, from.get())] = client;
            if (g_placer) g_placer(from.get(), client.get());
            shared::FetchReply done{};
            done.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
            replyTo(from, h.txn, done);
        }
        return;
    }

    case O::Get: {
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.url_[sizeof(req.url_) - 1] = '\0';
        const bool web = (req.flags_ & shared::kFetchWeb) != 0;
        // A long address comes in a descriptor. It's read once and passed on as our own
        // copy: the client could change its copy after we'd checked it.
        std::string long_url;
        UniqueFd url_copy;
        const bool post = web && (req.flags_ & shared::kFetchPost);
        const bool doc_cookie = web && (req.flags_ & shared::kFetchDocCookie) && (req.flags_ & shared::kFetchCookies);
        const bool script = web && !post && !doc_cookie && (req.flags_ & shared::kFetchScript);
        if (!web || !doc_cookie) req.flags_ &= ~shared::kFetchDocCookie;
        req.flags_ &= ~shared::kFetchAppHost;   // (ours to say)
        if (!web) req.flags_ &= ~(shared::kFetchUrlInFd | shared::kFetchPost | shared::kFetchCookies | shared::kFetchScript);
        if (doc_cookie) {
            // "<page url>\nR" or "<page url>\nW<cookie>": the page's address checked like
            // any other, and below, that it's this process's site; xfetch checks the rest.
            std::string request;
            const size_t eol = readLongUrl(fd.get(), request, fetch_policy::kWebMaxUrl + 8192) ? request.find('\n') : std::string::npos;
            const bool ok = eol != std::string::npos && eol < fetch_policy::kWebMaxUrl && eol + 1 < request.size() &&
                            (request[eol + 1] == 'R' || request[eol + 1] == 'W');
            if (!ok || !(url_copy = textFd(request))) {
                fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
                return;
            }
            long_url = request.substr(0, eol);
            req.flags_ &= ~(shared::kFetchUrlInFd | shared::kFetchPost | shared::kFetchScript);
        } else if (script) {
            // "<method>\n<url>\n<headers>\n\n<body>": each part checked, and passed on
            // rebuilt from what was checked (nothing the client could slip in after).
            std::string request;
            bool ok = readLongUrl(fd.get(), request, fetch_policy::kWebMaxScriptRequest);
            const size_t m_end = ok ? request.find('\n') : std::string::npos;
            const size_t u_end = m_end == std::string::npos ? std::string::npos : request.find('\n', m_end + 1);
            std::string rebuilt;
            if (u_end == std::string::npos) ok = false;
            if (ok) {
                const std::string method = request.substr(0, m_end);
                long_url = request.substr(m_end + 1, u_end - m_end - 1);
                ok = fetch_policy::scriptMethodAllowed(method) && long_url.size() < fetch_policy::kWebMaxUrl;
                rebuilt = method + "\n" + long_url + "\n";
                size_t at = u_end + 1;
                while (ok) {
                    const size_t eol = request.find('\n', at);
                    if (eol == std::string::npos) { ok = false; break; }
                    if (eol == at) { at = eol + 1; break; }   // the blank line: the body follows
                    const std::string line = request.substr(at, eol - at);
                    const size_t colon = line.find(':');
                    if (colon == std::string::npos) { ok = false; break; }
                    std::string name = line.substr(0, colon), value = line.substr(colon + 1);
                    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
                    if (fetch_policy::scriptHeaderAllowed(name, value)) rebuilt += name + ": " + value + "\n";
                    at = eol + 1;
                }
                if (ok) rebuilt += "\n" + request.substr(std::min(at, request.size()));
            }
            if (!ok || !(url_copy = textFd(rebuilt))) {
                fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
                return;
            }
            req.flags_ &= ~shared::kFetchUrlInFd;
        } else if (post) {
            // "<url>\n<content type>\n<body>": the address is checked like any other.
            std::string request;
            const size_t first = readLongUrl(fd.get(), request, fetch_policy::kWebMaxPost) ? request.find('\n') : std::string::npos;
            const size_t second = first == std::string::npos ? std::string::npos : request.find('\n', first + 1);
            if (second == std::string::npos || first >= fetch_policy::kWebMaxUrl ||
                !fetch_policy::formContentTypeAllowed(request.substr(first + 1, second - first - 1)) || !(url_copy = textFd(request))) {
                fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
                return;
            }
            long_url = request.substr(0, first);
            req.flags_ &= ~shared::kFetchUrlInFd;
        } else if (web && (req.flags_ & shared::kFetchUrlInFd)) {
            if (!readLongUrl(fd.get(), long_url) || !(url_copy = textFd(long_url))) {
                fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
                return;
            }
        }
        const std::string url = long_url.empty() ? wireString(req.url_) : long_url;
        // Browsing is for our web engine alone, the viewer or the Browser app built on
        // it, known by what they run.
        const std::string app = web && peer::isOneOf(client->fd(), {"xwebview", "browser"}) ? fetch_policy::kWebApp : verifiedAppId(client->fd());
        bool permitted = web ? app == fetch_policy::kWebApp && fetch_policy::webUrlAllowed(url)
                             : fetch_policy::allowed(app, req.url_);
        if (!web && !permitted && !app.empty()) {
            // An app from outside: a host its bundle names, once the user agrees.
            for (const auto& a : installedApps()) {
                if (a.id != app || a.system || !fetch_policy::namedHost(a.hosts, req.url_)) continue;
                const bool decided = AppSandboxService::decided(app, PermissionStore::Net);
                if (decided && !AppSandboxService::isAllowed(app, PermissionStore::Net)) break;
                if (!decided || !fetch_policy::hasHosts(AppSandboxService::allowedHosts(app), a.hosts)) {
                    consent::hold(app, a.name, PermissionStore::Net, client, msg, a.hosts);   // asked; the answer replays it
                    return;
                }
                permitted = true;
                req.flags_ |= shared::kFetchAppHost;
                break;
            }
        }
        // The compositor's identity can't be claimed by an app's manifest.
        if (app == fetch_policy::kCompositor || !permitted) {
            std::cerr << "[Fetch] DENIED: " << (app.empty() ? "unknown app" : app) << " → " << url.substr(0, 200) << "\n";
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        if (web && (req.flags_ & shared::kFetchCookies)) {
            const std::string site = fetch_policy::webSite(url);
            WebClient& w = webClientLocked(client);
            if (w.site.empty()) w.site = site;
            if (site.empty() || site != w.site) {
                std::cerr << "[Fetch] no cookies: " << site << " for a process of " << w.site << "\n";
                req.flags_ &= ~shared::kFetchCookies;
                if (doc_cookie) {   // another site's cookies: not this process's to read or set
                    fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
                    return;
                }
            }
        }
        auto provider = g_provider.lock();
        if (!provider) { fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable); return; }
        if (g_pending.size() >= kMaxPending) { fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable); return; }

        uint32_t id = nextIdLocked();
        shared::XBusMessage fwd = msg;
        fwd.transaction_id_ = id;
        fwd.opcode_ = static_cast<uint32_t>(O::Get);
        std::memcpy(fwd.payload_, &req, sizeof(req));
        if (!provider->sendMessage({reinterpret_cast<const uint8_t*>(&fwd), sizeof(fwd)}, url_copy ? url_copy.get() : -1)) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        g_pending[id] = {client, msg.transaction_id_};
        return;
    }
    }
    fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
}

FetchBroker::Result FetchBroker::fetchBlocking(const std::string& url, std::chrono::seconds timeout) noexcept {
    Result out;
    if (!fetch_policy::allowed(fetch_policy::kCompositor, url)) {
        std::cerr << "[Fetch] DENIED: compositor → " << url << " (not in fetch_policy.h)\n";
        out.status = shared::FetchStatus::Denied;
        return out;
    }
    auto promise = std::make_shared<std::promise<std::pair<shared::FetchReply, UniqueFd>>>();
    auto future = promise->get_future();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (std::this_thread::get_id() == g_loop_thread) {
            std::cerr << "[Fetch] fetchBlocking called on the main loop (would deadlock): " << url << "\n";
            return out;
        }
        auto provider = g_provider.lock();
        if (!provider || g_pending.size() >= kMaxPending) return out;
        shared::XBusMessage m{};
        m.magic_ = shared::XBUS_MAGIC;
        m.transaction_id_ = nextIdLocked();
        std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
        m.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::Get);
        shared::FetchRequest req{};
        if (url.size() >= sizeof(req.url_)) { out.status = shared::FetchStatus::BadRequest; return out; }
        std::strncpy(req.url_, url.c_str(), sizeof(req.url_) - 1);
        std::memcpy(m.payload_, &req, sizeof(req));
        if (!provider->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)})) return out;
        g_pending[m.transaction_id_] = {{}, 0, promise};
    }
    if (future.wait_for(timeout) != std::future_status::ready) return out;   // (its late reply is dropped)
    auto [reply, fd] = future.get();
    out.status = static_cast<shared::FetchStatus>(reply.status_);
    out.http_status = reply.http_status_;
    if (out.ok()) {
        if (!fd) { out.status = shared::FetchStatus::NetworkError; return out; }
        out.body.resize(reply.size_);
        size_t got = 0;
        while (got < out.body.size()) {
            ssize_t r = ::pread(fd.get(), out.body.data() + got, out.body.size() - got, static_cast<off_t>(got));
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        out.body.resize(got);
    }
    return out;
}

bool FetchBroker::fetchToFile(const std::string& url, const std::string& path,
                              std::chrono::seconds timeout) noexcept {
    Result r = fetchBlocking(url, timeout);
    if (!r.ok()) {
        std::cerr << "[Fetch] " << url << " failed (status " << static_cast<int>(r.status)
                  << ", HTTP " << r.http_status << ")\n";
        return false;
    }
    // mkstemp: a new file of our own (O_EXCL, never a pre-planted symlink —
    // package downloads land in the shared /tmp), renamed into place.
    std::string tmp = path + ".XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0) return false;
    size_t off = 0;
    while (off < r.body.size()) {
        ssize_t w = ::write(fd, r.body.data() + off, r.body.size() - off);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    const bool written = off == r.body.size() && ::close(fd) == 0;
    if (!written || std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (!written) ::close(fd);
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace fbx::xserver
