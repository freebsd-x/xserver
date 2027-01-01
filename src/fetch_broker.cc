#include <algorithm>
#include "xserver/told_url.h"
#include "shared/web_identity.h"
#include "shared/app_data.h"
#include <deque>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "shared/web_socket_stream.h"
#include "xserver/aside.h"
#include "xserver/wire_string.h"
#include "xserver/fetch_broker.h"
#include "xserver/file_chooser_service.h"
#include "xserver/desktop_services.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/consent_broker.h"
#include "xserver/fetch_policy.h"
#include "xserver/ipc_socket.h"
#include "xserver/peer_identity.h"
#include "xserver/safe_store.h"
#include "xserver/tab_session.h"
#include "shared/personal_data.h"
#include "xserver/user_files.h"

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
    uint32_t download = 0;   // a download's id (then neither client nor internal)
};

// The Browser's downloads: ours, not a tab's, so closing the tab doesn't end one. Each
// is written to "<name>.part" in ~/Downloads by xfetch and renamed when it's all come
// (the Downloads service, watching the folder, then says it's finished).
struct Download {
    uint32_t    id = 0;
    std::string dir;    // its folder: ~/Downloads, or where the user picked
    std::string name;   // the file's, in the folder
    bool        chosen = false;   // its name the user's (said yes to replacing one there)
    shared::DownloadState state = shared::DownloadState::Active;
    uint64_t    received = 0, total = 0;
};
std::vector<Download> g_downloads;   // newest last
uint32_t g_next_download = 1;
constexpr size_t kMaxDownloads = 200;      // kept for the list (the oldest finished go)
constexpr size_t kMaxActiveDownloads = 16;

std::string downloadsDir() {
    const char* home = std::getenv("HOME");
    return std::string(home && *home ? home : "/tmp") + "/Downloads";
}

Download* downloadLocked(uint32_t id) {
    for (Download& d : g_downloads)
        if (d.id == id) return &d;
    return nullptr;
}

// One that didn't finish: its part goes (it's already gone if it was cancelled).
void downloadEndedLocked(uint32_t id, bool ok, uint64_t size) {
    Download* d = downloadLocked(id);
    if (!d) return;
    const std::string dir = d->dir + "/";
    const std::string part = dir + d->name + ".part";
    if (ok && d->state == shared::DownloadState::Active) {
        // Its name may have been taken meanwhile: the next free one, then (not one the
        // user picked: they said to replace what's there).
        std::string name = d->name;
        struct stat st{};
        for (int n = 2; !d->chosen && ::lstat((dir + name).c_str(), &st) == 0 && n < 1000; ++n) {
            const size_t dot = d->name.rfind('.');
            const bool ext = dot != std::string::npos && dot > 0;
            name = (ext ? d->name.substr(0, dot) : d->name) + " (" + std::to_string(n) + ")" + (ext ? d->name.substr(dot) : "");
        }
        if (::rename(part.c_str(), (dir + name).c_str()) == 0) {
            d->name = name;
            d->state = shared::DownloadState::Done;
            d->received = d->total = size;
            std::cout << "[Fetch] download " << d->id << " finished" << toldName(name) << " (" << size << " bytes)\n";
            return;
        }
    }
    if (d->state == shared::DownloadState::Active) {
        ::unlink(part.c_str());
        d->state = shared::DownloadState::Failed;
        std::cout << "[Fetch] download " << d->id << " failed" << toldName(d->name) << "\n";
    }
}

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
    (void)c->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, false, fd);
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
        } else if (p.download) {
            downloadEndedLocked(p.download, false, 0);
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
    (void)c->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, false, fd);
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
    aside([weak = std::weak_ptr<IpcSocket>(client), txn = msg.transaction_id_, host, port, public_only] {
        std::string error;
        UniqueFd s = connectTo(host, port, error, public_only);
        if (auto c = weak.lock()) {
            if (s) replyConnect(c, txn, shared::FetchStatus::Ok, {}, s.get());
            else replyConnect(c, txn, shared::FetchStatus::NetworkError, error);
        }
        g_connecting.fetch_sub(1);
    });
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
std::function<std::string()> g_locale;
uint32_t languageBits() {
    return (g_locale ? shared::webLanguage(g_locale()) : 0u) << shared::kFetchLanguageShift;
}
std::function<void(const IpcSocket*, const IpcSocket*, std::function<void()>)> g_placer;

// Tabs, a process each. A group is the Browser windows shown in one place, one at
// a time, in their order.
std::vector<std::vector<std::weak_ptr<IpcSocket>>> g_groups;
std::function<void(const IpcSocket*, const IpcSocket*, std::function<void()>)> g_shower;
std::function<std::string(const IpcSocket*)> g_titler;
std::function<void(const std::shared_ptr<IpcSocket>&)> g_ender;
std::function<bool(const std::shared_ptr<IpcSocket>&)> g_asker;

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

// The Browser's tabs kept for later (tab_session.h): each open tab's state as it last
// said, the closed ones to open again, and the open ones on disk for the next start.
struct KeptTab {
    std::weak_ptr<IpcSocket> socket;
    std::string              state;     // "" for one restoring a session (not saved)
    bool                     closed = false;   // by itself: not in the session any more
    bool                     ending = false;   // with its window: there, but nothing it says counts
};
std::vector<KeptTab>    g_kept_tabs;
// The tabs of a Browser that ended suddenly, till the user has said whether to open them,
// and the tab that asks: in the session still, should this one end suddenly too.
std::vector<std::string> g_lost_tabs;
std::weak_ptr<IpcSocket> g_lost_asker;
std::deque<std::string> g_closed_tabs;

// Each tab's id while it's open, for the Browser to name one by: the row a tab shows may
// be older than the group (it's busy), and a place in it another tab's by now.
uint32_t tabIdLocked(const std::shared_ptr<IpcSocket>& c) {
    static std::vector<std::pair<std::weak_ptr<IpcSocket>, uint32_t>> ids;
    static uint32_t last = 0;
    std::erase_if(ids, [](const auto& e) { return e.first.expired(); });
    for (const auto& [w, id] : ids)
        if (w.lock() == c) return id;
    if (++last == 0) ++last;
    ids.emplace_back(c, last);
    return last;
}

std::string sessionPath() {
    const std::string dir = fbx::shared::appdata::data("com.freebsdx.browser", "browser");
    ::mkdir(dir.c_str(), 0700);
    return dir + "/session";
}

// A tab that's gone, though the compositor may not have let go of its connection yet (a
// window closing ends its tabs at once: the next Browser started asks for the session
// before they're all dropped). Its end of the socket hung up.
bool goneTab(const KeptTab& k) {
    const auto socket = k.socket.lock();
    if (!socket) return true;
    pollfd p{socket->fd(), POLLIN, 0};
    return ::poll(&p, 1, 0) == 1 && (p.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
}

KeptTab* keptTabLocked(const IpcSocket* c) {
    std::erase_if(g_kept_tabs, [](const KeptTab& k) { return k.socket.expired(); });
    for (KeptTab& k : g_kept_tabs)
        if (k.socket.lock().get() == c) return &k;
    return nullptr;
}

// The open tabs, in their windows' order, then any not in a group yet. Written when a tab
// says something and when a window's closed; not as a process ends, which may be a crash
// that takes them all, one by one: then they're the tabs to offer on the next start.
void saveSessionLocked() {
    std::vector<std::string> states;
    const auto add = [&](const IpcSocket* c) {
        for (const KeptTab& k : g_kept_tabs)
            if (k.socket.lock().get() == c && !k.closed && !k.ending && !goneTab(k) && !k.state.empty() && states.size() < tabsession::kMostTabs) states.push_back(k.state);
    };
    std::vector<const IpcSocket*> grouped;
    for (const auto& g : g_groups)
        for (const auto& w : g)
            if (auto s = w.lock()) {
                add(s.get());
                grouped.push_back(s.get());
            }
    for (const KeptTab& k : g_kept_tabs)
        if (auto s = k.socket.lock(); s && std::find(grouped.begin(), grouped.end(), s.get()) == grouped.end()) add(s.get());
    if (g_lost_asker.expired()) g_lost_tabs.clear();
    for (const std::string& s : g_lost_tabs)
        if (states.size() < tabsession::kMostTabs) states.push_back(s);
    safestore::write(sessionPath(), tabsession::sessionFile(states));
}

// Closes the tab `id` of the group `asker` is of (FetchOpcode::TabClose), without a word
// from its own process, which may be busy or hang; one whose page may ask to stay is asked
// first (true too).
bool closeTabLocked(const std::shared_ptr<IpcSocket>& asker, uint32_t id) {
    auto* g = groupOfLocked(asker.get());
    if (!g || g->size() < 2) return false;
    size_t i = 0;
    std::shared_ptr<IpcSocket> tab;
    for (; i < g->size(); ++i)
        if (auto s = (*g)[i].lock(); s && tabIdLocked(s) == id) {
            tab = std::move(s);
            break;
        }
    if (!tab) return false;
    if (g_asker && g_asker(tab)) return true;
    const std::shared_ptr<IpcSocket> next = (*g)[i + 1 < g->size() ? i + 1 : i - 1].lock();
    g->erase(g->begin() + static_cast<std::ptrdiff_t>(i));
    KeptTab* kept = keptTabLocked(tab.get());
    if (!kept) kept = &g_kept_tabs.emplace_back(KeptTab{tab, {}, false, false});
    if (!kept->closed && !kept->state.empty()) tabsession::pushClosed(g_closed_tabs, kept->state);
    kept->closed = true;
    saveSessionLocked();
    auto end = [weak = std::weak_ptr<IpcSocket>(tab)] {
        if (auto s = weak.lock(); s && g_ender) g_ender(s);
    };
    // (The one in front: gone once the next has its place, not a moment of nothing.)
    if (tab == asker && next && g_shower) g_shower(tab.get(), next.get(), std::move(end));
    else end();
    return true;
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

void FetchBroker::onLanguage(std::function<std::string()> locale) noexcept { g_locale = std::move(locale); }

void FetchBroker::onTabs(std::function<void(const IpcSocket*, const IpcSocket*, std::function<void()>)> shower,
                         std::function<std::string(const IpcSocket*)> titler,
                         std::function<void(const std::shared_ptr<IpcSocket>&)> ender,
                         std::function<bool(const std::shared_ptr<IpcSocket>&)> asker) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    g_shower = std::move(shower);
    g_titler = std::move(titler);
    g_ender = std::move(ender);
    g_asker = std::move(asker);
}

std::vector<std::shared_ptr<IpcSocket>> FetchBroker::tabsOf(const std::shared_ptr<IpcSocket>& tab) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<std::shared_ptr<IpcSocket>> tabs;
    if (const auto* g = groupOfLocked(tab.get()))
        for (const auto& w : *g)
            if (auto s = w.lock()) tabs.push_back(std::move(s));
    return tabs;
}

bool FetchBroker::closeTab(const std::shared_ptr<IpcSocket>& shown, uint32_t id) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return closeTabLocked(shown, id);
}

bool FetchBroker::downloading() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return std::ranges::any_of(g_downloads, [](const Download& d) { return d.state == shared::DownloadState::Active; });
}

uint32_t FetchBroker::tabId(const std::shared_ptr<IpcSocket>& tab) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return tabIdLocked(tab);
}

bool FetchBroker::showTab(const std::shared_ptr<IpcSocket>& shown, Go go, uint32_t n) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto* g = groupOfLocked(shown.get());
    if (!g || g->size() < 2) return false;
    const size_t count = g->size(), at = indexInGroup(*g, shown.get());
    size_t to = count;
    switch (go) {
    case Go::Next: to = (at + 1) % count; break;
    case Go::Before: to = (at + count - 1) % count; break;
    case Go::Place: to = n; break;
    case Go::Last: to = count - 1; break;
    case Go::Id:
        for (size_t i = 0; i < count && to == count; ++i)
            if (const auto s = (*g)[i].lock(); s && tabIdLocked(s) == n) to = i;
        break;
    }
    const auto tab = to < count ? (*g)[to].lock() : nullptr;
    if (!tab) return false;
    if (tab != shown && g_shower) g_shower(shown.get(), tab.get(), nullptr);
    return true;
}

std::vector<std::shared_ptr<IpcSocket>> FetchBroker::windowClosed(const std::shared_ptr<IpcSocket>& shown) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<std::shared_ptr<IpcSocket>> others;
    std::vector<std::shared_ptr<IpcSocket>> tabs;
    if (auto* g = groupOfLocked(shown.get())) {
        for (const auto& w : *g)
            if (auto s = w.lock()) tabs.push_back(std::move(s));
        g->clear();
    } else {
        tabs.push_back(shown);
    }
    // (Closed by the user: not to be offered on the next start, but Ctrl+Shift+T has them,
    // the first of them first.)
    for (size_t i = tabs.size(); i-- > 0;) {
        KeptTab* kept = keptTabLocked(tabs[i].get());
        if (!kept) kept = &g_kept_tabs.emplace_back(KeptTab{tabs[i], {}, false, false});
        if (!kept->closed && !kept->ending) tabsession::pushClosed(g_closed_tabs, kept->state);
        kept->ending = true;
        if (g_lost_asker.lock() == tabs[i]) g_lost_asker.reset();
    }
    saveSessionLocked();
    for (auto& s : tabs)
        if (s != shown) others.push_back(std::move(s));
    return others;
}

void FetchBroker::sessionEnds() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    std::erase_if(g_kept_tabs, [](const KeptTab& k) { return k.socket.expired(); });
    if (g_kept_tabs.empty()) return;   // (no Browser: what an earlier one left is still to be offered)
    for (KeptTab& k : g_kept_tabs) k.ending = true;
    // A question not answered yet is asked again next time.
    saveSessionLocked();
}

std::vector<std::shared_ptr<IpcSocket>> FetchBroker::tabGone(const std::shared_ptr<IpcSocket>& client) noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<std::shared_ptr<IpcSocket>> others;
    auto* g = groupOfLocked(client.get());
    if (!g || g->size() < 2) return others;
    const size_t i = indexInGroup(*g, client.get());
    g->erase(g->begin() + static_cast<std::ptrdiff_t>(i));
    for (size_t n = i; n < g->size(); ++n)
        if (auto s = (*g)[n].lock()) others.push_back(std::move(s));
    for (size_t n = i; n-- > 0;)
        if (auto s = (*g)[n].lock()) others.push_back(std::move(s));
    // (The session on disk stays as it is till a tab says something: all of them may be
    // ending, one by one, and they're what the next start brings back.)
    if (KeptTab* kept = keptTabLocked(client.get()); kept && !kept->closed && !kept->ending) {
        tabsession::pushClosed(g_closed_tabs, kept->state);
        kept->closed = true;
    }
    return others;
}

void FetchBroker::onHandoff(std::function<bool(const shared::XBusMessage&)> launcher,
                            std::function<void(const IpcSocket* from, const IpcSocket* to, std::function<void()> placed)> placer) noexcept {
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

// A name for a file in the Downloads folder: its last part, no control characters, not
// hidden, not too long; else from the address; else "download".
std::string downloadName(std::string name, const std::string& url) {
    if (size_t slash = name.find_last_of("/\\"); slash != std::string::npos) name = name.substr(slash + 1);
    std::erase_if(name, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
    while (!name.empty() && (name.front() == '.' || name.front() == ' ')) name.erase(name.begin());
    while (!name.empty() && name.back() == ' ') name.pop_back();
    if (name.ends_with(".part")) name.resize(name.size() - 5);
    if (name.empty()) {
        std::string path = url.substr(0, url.find_first_of("?#"));
        if (size_t scheme = path.find("://"); scheme != std::string::npos) path = path.substr(scheme + 3);
        if (size_t slash = path.find('/'); slash != std::string::npos && slash + 1 < path.size()) {
            path = path.substr(path.rfind('/') + 1);
            std::string decoded;
            for (size_t i = 0; i < path.size(); ++i) {
                if (path[i] == '%' && i + 2 < path.size() && std::isxdigit(static_cast<unsigned char>(path[i + 1])) &&
                    std::isxdigit(static_cast<unsigned char>(path[i + 2]))) {
                    decoded += static_cast<char>(std::stoi(path.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                } else {
                    decoded += path[i];
                }
            }
            if (decoded.find('/') == std::string::npos) return downloadName(decoded, "");
        }
        return "download";
    }
    if (name.size() > 120) {
        // Cut keeping its extension, and not inside a UTF-8 character.
        const size_t dot = name.rfind('.');
        const std::string ext = dot != std::string::npos && name.size() - dot <= 12 ? name.substr(dot) : "";
        size_t keep = 120 - ext.size();
        while (keep > 0 && (static_cast<unsigned char>(name[keep]) & 0xC0) == 0x80) --keep;
        name = name.substr(0, keep) + ext;
    }
    return name;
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

// A download begins: its file made in `dir` ("<name>.part", the name `wanted` or, unless
// the user chose it, the next free one), xfetch told to write it, and `client` answered.
void startDownloadLocked(const std::shared_ptr<IpcSocket>& client, uint32_t txn, const std::string& url, uint32_t flags,
                         const std::string& dir, const std::string& wanted, bool chosen) {
    const size_t active = static_cast<size_t>(std::count_if(g_downloads.begin(), g_downloads.end(),
        [](const Download& d) { return d.state == shared::DownloadState::Active; }));
    auto provider = g_provider.lock();
    if (!provider || active >= kMaxActiveDownloads || g_pending.size() >= kMaxPending) {
        fail(client, txn, shared::FetchStatus::Unavailable);
        return;
    }
    // Its file: a free name, made here (O_EXCL: never one that's there).
    if (!chosen) (void)::mkdir(dir.c_str(), 0755);
    const std::string& base = wanted;
    std::string name = base;
    UniqueFd file;
    struct stat st{};
    for (int n = 2; n < 1000; ++n) {
        if (chosen || ::lstat((dir + "/" + name).c_str(), &st) != 0) {
            file = UniqueFd(::open((dir + "/" + name + ".part").c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644));
            if (file || errno != EEXIST || chosen) break;
        }
        const size_t dot = base.rfind('.');
        const bool ext = dot != std::string::npos && dot > 0;
        name = (ext ? base.substr(0, dot) : base) + " (" + std::to_string(n) + ")" + (ext ? base.substr(dot) : "");
    }
    const std::string first = url + "\n";   // (xfetch reads it, then empties the file)
    if (!file || ::write(file.get(), first.data(), first.size()) != static_cast<ssize_t>(first.size())) {
        if (file) ::unlink((dir + "/" + name + ".part").c_str());
        std::cerr << "[Fetch] download: can't make its file" << toldName(dir + "/" + name + ".part") << ": " << std::strerror(errno) << "\n";
        fail(client, txn, shared::FetchStatus::NetworkError);
        return;
    }
    const uint32_t id = nextIdLocked();
    shared::XBusMessage fwd{};
    fwd.magic_ = shared::XBUS_MAGIC;
    fwd.transaction_id_ = id;
    std::strncpy(fwd.service_name_, kName, sizeof(fwd.service_name_) - 1);
    fwd.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::Get);
    shared::FetchRequest out{};
    out.flags_ = (flags & ~shared::kFetchLanguageMask) | languageBits();
    std::memcpy(fwd.payload_, &out, sizeof(out));
    if (!provider->sendMessage({reinterpret_cast<const uint8_t*>(&fwd), sizeof(fwd)}, file.get())) {
        ::unlink((dir + "/" + name + ".part").c_str());
        fail(client, txn, shared::FetchStatus::Unavailable);
        return;
    }
    Download d;
    d.id = g_next_download++;
    d.dir = dir;
    d.name = name;
    d.chosen = chosen;
    if (g_downloads.size() >= kMaxDownloads) {
        auto old = std::find_if(g_downloads.begin(), g_downloads.end(),
                                [](const Download& x) { return x.state != shared::DownloadState::Active; });
        if (old != g_downloads.end()) g_downloads.erase(old);
    }
    g_downloads.push_back(d);
    Pending p{};
    p.download = d.id;
    g_pending[id] = p;
    std::cout << "[Fetch] download " << d.id << toldName(name) << "\n";
    shared::FetchReply r{};
    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
    const std::string text = std::to_string(d.id) + "\n" + name + "\n";
    r.size_ = text.size();
    const UniqueFd said = textFd(text);
    replyTo(client, txn, r, said ? said.get() : -1);
}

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
        if (p.download) {
            downloadEndedLocked(p.download, r.status_ == static_cast<int32_t>(shared::FetchStatus::Ok), r.size_);
            return;
        }
        if (p.internal) {   // a compositor service waiting in fetchBlocking reads the body itself
            p.internal->set_value({r, std::move(fd)});
            return;
        }
        auto c = p.client.lock();
        if (!c) return;
        replyTo(c, p.txn, r, fd ? fd.get() : -1);
        return;
    }

    case O::ProviderProgress: {
        if (client != g_provider.lock()) return;
        auto it = g_pending.find(msg.transaction_id_);
        if (it == g_pending.end() || !it->second.download) return;
        shared::FetchReply r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        if (Download* d = downloadLocked(it->second.download)) d->total = r.size_;
        return;
    }

    case O::Download: {
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        // "<url>\n<the name it suggests>\n", read once (the client could change its copy).
        std::string asked;
        const size_t eol = readLongUrl(fd.get(), asked, fetch_policy::kWebMaxUrl + 1024) ? asked.find('\n') : std::string::npos;
        if (eol == std::string::npos || eol >= fetch_policy::kWebMaxUrl) {
            fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
            return;
        }
        const std::string url = asked.substr(0, eol);
        std::string suggested = asked.substr(eol + 1);
        suggested = suggested.substr(0, suggested.find('\n'));
        if (!fetch_policy::webUrlAllowed(url)) {
            std::cerr << "[Fetch] DENIED: download of " << toldUrl(url, true) << "\n";
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        uint32_t flags = shared::kFetchWeb | shared::kFetchDownload;
        if (req.flags_ & shared::kFetchCookies) {
            // As for its pages: the process's own site's cookies, no other's.
            const std::string site = fetch_policy::webSite(url);
            WebClient& w = webClientLocked(client);
            if (w.site.empty()) w.site = site;
            if (!site.empty() && site == w.site) flags |= shared::kFetchCookies;
        }
        if (!(req.flags_ & shared::kDownloadAskWhere)) {
            startDownloadLocked(client, msg.transaction_id_, url, flags, downloadsDir(), downloadName(suggested, url), false);
            return;
        }
        // Where the user picks (the shell's save dialog, which asks before replacing one).
        const std::string name = downloadName(suggested, url);
        const uint32_t txn = msg.transaction_id_;
        const bool picking = FileChooserService::askToSave("Save " + shared::personal::cut(name, 40), downloadsDir() + "//" + name, client,
            [weak = std::weak_ptr<IpcSocket>(client), txn, url, flags](bool chosen, const std::string& path) {
                std::lock_guard<std::mutex> lk(g_mu);
                const auto c = weak.lock();
                if (!c) return;
                const size_t slash = path.rfind('/');
                if (!chosen || slash == std::string::npos || slash + 1 >= path.size() || path[0] != '/') {
                    fail(c, txn, shared::FetchStatus::Cancelled);
                    return;
                }
                startDownloadLocked(c, txn, url, flags, slash == 0 ? "/" : path.substr(0, slash), path.substr(slash + 1), true);
            });
        if (!picking) fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
        return;
    }

    case O::DownloadList: {
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        std::string text;
        for (auto it = g_downloads.rbegin(); it != g_downloads.rend(); ++it) {
            uint64_t received = it->received;
            struct stat st{};
            if (it->state == shared::DownloadState::Active && ::stat((it->dir + "/" + it->name + ".part").c_str(), &st) == 0)
                received = static_cast<uint64_t>(st.st_size);
            text += std::to_string(it->id) + "\t" + std::to_string(static_cast<uint32_t>(it->state)) + "\t" + std::to_string(received) +
                    "\t" + std::to_string(it->total) + "\t" + it->name + "\n";
        }
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
        r.size_ = text.size();
        const UniqueFd list = text.empty() ? UniqueFd{} : textFd(text);
        replyTo(client, msg.transaction_id_, r, list ? list.get() : -1);
        return;
    }

    case O::DownloadCancel:
    case O::DownloadOpen: {
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        Download* d = peer::isOneOf(client->fd(), {"xwebview", "browser"}) ? downloadLocked(req.flags_) : nullptr;
        if (!d) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        const std::string dir = d->dir;
        if (static_cast<O>(msg.opcode_) == O::DownloadCancel) {
            // Its part goes; xfetch, seeing that, stops (and its answer finds it cancelled).
            if (d->state == shared::DownloadState::Active) {
                ::unlink((dir + "/" + d->name + ".part").c_str());
                d->state = shared::DownloadState::Cancelled;
            }
        } else {
            // The shell opens it with its app, or the folder in Files.
            const bool file = req.url_[0] == shared::kDownloadOpenFile && d->state == shared::DownloadState::Done;
            shared::XBusMessage launch{};
            launch.magic_ = shared::XBUS_MAGIC;
            std::strncpy(launch.service_name_, "com.freebsdx.Shell", sizeof(launch.service_name_) - 1);
            launch.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::LaunchWithFile);
            shared::ShellLaunchRequest lr{};
            std::strncpy(lr.app_id_, file ? "file" : "com.freebsdx.files", sizeof(lr.app_id_) - 1);
            const std::string path = file ? dir + "/" + d->name : dir;
            if (path.size() >= sizeof(lr.file_path_) || !g_launcher) {
                fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
                return;
            }
            std::strncpy(lr.file_path_, path.c_str(), sizeof(lr.file_path_) - 1);
            std::memcpy(launch.payload_, &lr, sizeof(lr));
            if (!g_launcher(launch)) {
                fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
                return;
            }
        }
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
        replyTo(client, msg.transaction_id_, r);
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
        if (to != client && g_shower) g_shower(client.get(), to.get(), nullptr);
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
        if (const KeptTab* kept = keptTabLocked(client.get()); kept && (kept->closed || kept->ending)) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);   // (its row stays as it is till it's gone)
            return;
        }
        auto* g = groupOfLocked(client.get());
        std::string ids, titles;
        const auto add = [&](const std::shared_ptr<IpcSocket>& s) {
            std::string title = g_titler ? g_titler(s.get()) : std::string{};
            std::replace(title.begin(), title.end(), '\n', ' ');
            ids += " " + std::to_string(tabIdLocked(s));
            titles += title + "\n";
        };
        if (!g) add(client);
        else
            for (const auto& w : *g)
                if (auto s = w.lock()) add(s);
        const std::string text = std::to_string(g ? indexInGroup(*g, client.get()) : 0) + ids + "\n" + titles;
        UniqueFd out = textFd(text);
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(out ? shared::FetchStatus::Ok : shared::FetchStatus::Unavailable);
        r.size_ = text.size();
        replyTo(client, msg.transaction_id_, r, out ? out.get() : -1);
        return;
    }

    case O::TabClose: {
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        fail(client, msg.transaction_id_, closeTabLocked(client, req.flags_) ? shared::FetchStatus::Ok : shared::FetchStatus::BadRequest);
        return;
    }

    case O::TabState:
    case O::TabReopen:
    case O::SessionRestore: {
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        const auto op = static_cast<O>(msg.opcode_);
        groupOfLocked(client.get());   // (the groups without the tabs gone)
        KeptTab* kept = keptTabLocked(client.get());
        if (op == O::TabState) {
            std::string state;
            if (!readLongUrl(fd.get(), state, tabsession::kMostState) || state.empty()) {
                fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
                return;
            }
            if (!kept) kept = &g_kept_tabs.emplace_back(KeptTab{client, {}, false, false});
            if (kept->closed || kept->ending) {
                fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
                return;
            }
            kept->state = std::move(state);
            saveSessionLocked();
            fail(client, msg.transaction_id_, shared::FetchStatus::Ok);
            return;
        }
        std::string text;
        if (op == O::TabReopen) {
            if (!g_closed_tabs.empty()) {
                text = std::move(g_closed_tabs.back());
                g_closed_tabs.pop_back();
            }
        } else {
            // Only for the first tab: with others open, they're the session.
            shared::FetchRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            const bool others = std::any_of(g_kept_tabs.begin(), g_kept_tabs.end(), [&](const KeptTab& k) {
                return !k.closed && !k.ending && k.socket.lock().get() != client.get() && !goneTab(k);
            });
            if (!others) {
                if (!kept) g_kept_tabs.push_back(KeptTab{client, {}, false, false});   // (a second start waits for this one)
                if (g_lost_asker.lock() != client) {
                    const auto file = userfiles::readFile(sessionPath());
                    g_lost_tabs = file ? tabsession::readSession(*file) : std::vector<std::string>{};
                    g_lost_asker = client;
                }
            }
            if (g_lost_asker.lock() == client && !g_lost_tabs.empty()) {
                text = tabsession::pack(g_lost_tabs);
                if (!(req.flags_ & shared::kSessionLook)) {
                    g_lost_tabs.clear();
                    saveSessionLocked();
                }
            }
        }
        UniqueFd out = text.empty() ? UniqueFd{} : textFd(text);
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
                g_shower(from.get(), client.get(), nullptr);   // (in its place, the same size)
                if (h.behind) g_shower(client.get(), from.get(), nullptr);   // and the old one back in front
            }
            shared::FetchReply done{};
            done.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
            replyTo(from, h.txn, done);
        } else if (auto from = h.from.lock()) {
            // A tab going on to another site stays the same tab.
            if (g_lost_asker.lock() == from) g_lost_asker = client;
            if (auto* g = groupOfLocked(from.get())) (*g)[indexInGroup(*g, from.get())] = client;
            // The old one is told (and ends) once the new one is in its place: it has drawn
            // there (it stays shown till then, not a moment of nothing).
            auto told = [from, txn = h.txn] {
                shared::FetchReply done{};
                done.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                replyTo(from, txn, done);
            };
            if (g_placer) g_placer(from.get(), client.get(), std::move(told));
            else told();
        }
        return;
    }

    case O::ClearCookies:
    case O::ClearKept: {
        // xfetch keeps them: told to empty it, the answer relayed back as a Get's.
        const bool files = static_cast<O>(msg.opcode_) == O::ClearKept;
        auto provider = g_provider.lock();
        if (!peer::isOneOf(client->fd(), {"browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        if (!provider || g_pending.size() >= kMaxPending) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        const uint32_t id = nextIdLocked();
        shared::XBusMessage fwd{};
        fwd.magic_ = shared::XBUS_MAGIC;
        fwd.transaction_id_ = id;
        std::strncpy(fwd.service_name_, kName, sizeof(fwd.service_name_) - 1);
        fwd.opcode_ = static_cast<uint32_t>(O::Get);
        shared::FetchRequest out{};
        out.flags_ = shared::kFetchWeb | (files ? shared::kFetchClearKept : shared::kFetchClearCookies);
        std::memcpy(fwd.payload_, &out, sizeof(out));
        if (!provider->sendMessage({reinterpret_cast<const uint8_t*>(&fwd), sizeof(fwd)})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        Pending p{};
        p.client = client;
        p.txn = msg.transaction_id_;
        g_pending[id] = p;
        std::cout << (files ? "[Fetch] kept files cleared (asked)\n" : "[Fetch] cookies cleared (asked)\n");
        return;
    }

    case O::WebSocket: {
        // A page's WebSocket: checked here like its fetches, then carried by xfetch on a
        // stream of its own between the two (shared/web_socket_stream.h). The request goes
        // first on it, written here: the browser's end is handed over only after.
        if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        shared::FetchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string asked;
        const bool read = readLongUrl(fd.get(), asked, fetch_policy::kWebMaxUrl + fetch_policy::kMaxWebSocketOrigin + fetch_policy::kMaxWebSocketProtocols + 3);
        const size_t u_end = read ? asked.find('\n') : std::string::npos;
        const size_t o_end = u_end == std::string::npos ? std::string::npos : asked.find('\n', u_end + 1);
        const size_t p_end = o_end == std::string::npos ? std::string::npos : asked.find('\n', o_end + 1);
        if (p_end == std::string::npos) {
            fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
            return;
        }
        const std::string url = asked.substr(0, u_end);
        const std::string origin = asked.substr(u_end + 1, o_end - u_end - 1);
        const std::string protocols = asked.substr(o_end + 1, p_end - o_end - 1);
        const std::string http_url = fetch_policy::webSocketHttpUrl(url);
        if (http_url.empty() || !fetch_policy::webUrlAllowed(http_url) || !fetch_policy::webSocketOriginAllowed(origin) ||
            !fetch_policy::webSocketProtocolsAllowed(protocols)) {
            std::cerr << "[Fetch] DENIED: WebSocket to " << toldUrl(url, true) << "\n";
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        // Cookies as for a fetch: only this process's own site's.
        bool cookies = (req.flags_ & shared::kFetchCookies) != 0;
        if (cookies) {
            const std::string site = fetch_policy::webSite(http_url);
            const WebClient& w = webClientLocked(client);
            if (site.empty() || site != w.site) cookies = false;
        }
        auto provider = g_provider.lock();
        if (!provider) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        int pair[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        UniqueFd browser_end(pair[0]), xfetch_end(pair[1]);
        const int room = 256 * 1024;   // a page's messages come in bursts (a chat's backlog)
        for (const int s : pair) {
            (void)::setsockopt(s, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
            (void)::setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
        }
        // Never waiting here, on the compositor's thread: it fits, or it's refused.
        const std::string request = shared::web_socket::frame('R', url + "\n" + origin + "\n" + protocols + "\n" + (cookies ? "1" : "0") + "\n");
        if (::send(browser_end.get(), request.data(), request.size(), MSG_DONTWAIT | MSG_NOSIGNAL) != static_cast<ssize_t>(request.size())) {
            fail(client, msg.transaction_id_, shared::FetchStatus::BadRequest);
            return;
        }
        // The browser's end is a connection, not a way to make others.
        cap_rights_t rights;
        cap_rights_init(&rights, CAP_READ, CAP_WRITE, CAP_EVENT, CAP_FCNTL, CAP_FSTAT, CAP_GETSOCKOPT, CAP_SETSOCKOPT, CAP_SHUTDOWN);
        (void)cap_rights_limit(browser_end.get(), &rights);
        shared::XBusMessage fwd{};
        fwd.magic_ = shared::XBUS_MAGIC;
        fwd.transaction_id_ = nextIdLocked();   // (nothing comes back to it)
        std::strncpy(fwd.service_name_, kName, sizeof(fwd.service_name_) - 1);
        fwd.opcode_ = static_cast<uint32_t>(O::Get);
        shared::FetchRequest out{};
        out.flags_ = shared::kFetchWeb | shared::kFetchWebSocket | languageBits();
        std::memcpy(fwd.payload_, &out, sizeof(out));
        if (!provider->sendMessage({reinterpret_cast<const uint8_t*>(&fwd), sizeof(fwd)}, xfetch_end.get())) {
            fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable);
            return;
        }
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
        replyTo(client, msg.transaction_id_, r, browser_end.get());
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
        // What its site keeps, one way or the other: asked for alike, and checked alike.
        const bool doc_storage = web && (req.flags_ & shared::kFetchDocStorage) && !(req.flags_ & shared::kFetchDocCookie) && (req.flags_ & shared::kFetchCookies);
        const bool doc_cookie = doc_storage || (web && (req.flags_ & shared::kFetchDocCookie) && (req.flags_ & shared::kFetchCookies));
        const bool script = web && !post && !doc_cookie && (req.flags_ & shared::kFetchScript);
        if (!doc_cookie || doc_storage) req.flags_ &= ~shared::kFetchDocCookie;
        if (!doc_storage) req.flags_ &= ~shared::kFetchDocStorage;
        req.flags_ &= ~(shared::kFetchAppHost | shared::kFetchDownload | shared::kDownloadAskWhere | shared::kFetchClearCookies | shared::kFetchClearKept | shared::kFetchWebSocket);   // (ours to say)
        if (!web) req.flags_ &= ~shared::kFetchNavigate;
        if (!web || post || doc_cookie || (req.flags_ & shared::kFetchNavigate)) req.flags_ &= ~shared::kFetchKeep;
        if (!web) req.flags_ &= ~(shared::kFetchUrlInFd | shared::kFetchPost | shared::kFetchCookies | shared::kFetchScript);
        // An answer as it arrives: a script's request's only, and not one that may be kept.
        if (!script || (req.flags_ & shared::kFetchKeep)) req.flags_ &= ~shared::kFetchStream;
        if (doc_cookie) {
            // "<page url>\nR", "<page url>\nW<cookie, or changes>" or "<page url>\nI<request>" (IndexedDB): the page's address checked like
            // any other, and below, that it's this process's site; xfetch checks the rest.
            std::string request;
            const size_t eol = readLongUrl(fd.get(), request, fetch_policy::kWebMaxUrl + (doc_storage ? fetch_policy::kWebMaxDatabase : 8192)) ? request.find('\n') : std::string::npos;
            const bool ok = eol != std::string::npos && eol < fetch_policy::kWebMaxUrl && eol + 1 < request.size() &&
                            (request[eol + 1] == 'R' || request[eol + 1] == 'W' || (doc_storage && request[eol + 1] == 'I')) &&
                            (!doc_storage || request[eol + 1] == 'I' || request.size() <= fetch_policy::kWebMaxUrl + fetch_policy::kWebMaxStorage);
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
            std::cerr << "[Fetch] DENIED: " << (app.empty() ? "unknown app" : app) << " → " << toldUrl(url, web) << "\n";
            fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
            return;
        }
        if (web && (req.flags_ & shared::kFetchCookies)) {
            const std::string site = fetch_policy::webSite(url);
            WebClient& w = webClientLocked(client);
            if (w.site.empty()) w.site = site;
            if (site.empty() || site != w.site) {
                std::cerr << "[Fetch] no cookies: asked for another site than its process's"
                          << (wholeAddressesTold() ? ": " + site + ", " + w.site : std::string{}) << "\n";
                req.flags_ &= ~shared::kFetchCookies;
                if (doc_cookie) {   // another site's cookies: not this process's to read or set
                    fail(client, msg.transaction_id_, shared::FetchStatus::Denied);
                    return;
                }
            }
        }
        if (req.flags_ & shared::kFetchKeep) {
            // For which site's page, said here and not by the process: what one site loaded
            // isn't another's to find out.
            const std::string site = webClientLocked(client).site;
            if (!url_copy && !site.empty()) url_copy = textFd(url);
            if (site.empty() || site.size() >= sizeof(req.url_) || !url_copy) {
                req.flags_ &= ~shared::kFetchKeep;
            } else {
                if (!script) req.flags_ |= shared::kFetchUrlInFd;
                std::memset(req.url_, 0, sizeof(req.url_));
                std::memcpy(req.url_, site.data(), site.size());
            }
        }
        auto provider = g_provider.lock();
        if (!provider) { fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable); return; }
        if (g_pending.size() >= kMaxPending) { fail(client, msg.transaction_id_, shared::FetchStatus::Unavailable); return; }

        uint32_t id = nextIdLocked();
        shared::XBusMessage fwd = msg;
        fwd.transaction_id_ = id;
        fwd.opcode_ = static_cast<uint32_t>(O::Get);
        req.flags_ &= ~shared::kFetchLanguageMask;
        if (web) req.flags_ |= languageBits();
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
        std::cerr << "[Fetch] DENIED: compositor → " << toldUrl(url, false) << " (not in fetch_policy.h)\n";
        out.status = shared::FetchStatus::Denied;
        return out;
    }
    auto promise = std::make_shared<std::promise<std::pair<shared::FetchReply, UniqueFd>>>();
    auto future = promise->get_future();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (std::this_thread::get_id() == g_loop_thread) {
            std::cerr << "[Fetch] fetchBlocking called on the main loop (would deadlock): " << toldUrl(url, false) << "\n";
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
        std::cerr << "[Fetch] " << toldUrl(url, false) << " failed (status " << static_cast<int>(r.status)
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
