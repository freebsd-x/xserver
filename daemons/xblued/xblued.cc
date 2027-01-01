// xblued — FreeBSD-X's Bluetooth daemon (root).
//
// Owns the local Bluetooth adapter through a raw HCI socket (libbluetooth's
// bt_devopen on "ubt0hci"), brings it up, runs discovery and remote-name
// lookups, keeps the paired-device database, and serves the compositor over
// /var/run/xblued.sock (protocol: include/xserver/xblued_protocol.h). The
// adapter logic is the pure Adapter in xblued_adapter.h; this file only moves
// bytes. Design: core/xserver/docs/xblued-design.md.
//
// The adapter may not exist yet (no firmware, unplugged, rfkill'd): xblued
// starts anyway and keeps trying every few seconds, so it's ready the moment
// devd brings ubt0 up.
//
// Environment (read before it's scrubbed):
//   XBLUED_SOCK        socket path (default /var/run/xblued.sock)
//   XBLUED_COMPOSITOR  ':'-separated compositor binaries allowed to connect
//                      (root may always connect)
//   XBLUED_DB          paired-device database (default /var/db/xblued/devices)
//   XBLUED_NODE        HCI node (default ubt0hci)
//   XBLUED_FAKE_HCI_FD test mode: use this inherited fd as the controller
//   XBLUED_FAKE_HID    test mode too: a folder of sockets for keyboards, mice and /dev/uinput
//
// Keyboards and mice have a process each, "xblued --input" (hid_link.h), started by this one.

#include "hid_host.h"
#include "xserver/hci.h"
#include "xserver/peer_identity.h"
#include "xserver/xblued_adapter.h"
#include "xserver/xblued_protocol.h"

#define L2CAP_SOCKET_CHECKED
#include <bluetooth.h>

#include <sys/ioctl.h>
#include <netgraph.h>
#include <netgraph/ng_message.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <sstream>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

using namespace fbx::xserver;
using namespace fbx::xserver::xblued;

namespace {

constexpr int64_t kRetryAdapterMs = 3000;

std::string g_db_path = "/var/db/xblued/devices";
std::string g_node = "ubt0hci";
int g_fake_hci_fd = -1;
std::string g_fake_hid;
HidHost* g_hid = nullptr;
std::vector<std::string> g_allowed;          // real paths of allowed compositors (at start)
std::vector<std::string> g_allowed_given;    // as given: links resolved again at each check
int g_sig_pipe[2] = {-1, -1};

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void on_signal(int) {
    const char b = 'T';
    (void)!::write(g_sig_pipe[1], &b, 1);
}

void load_allowed(const char* env) {
    std::string list = (env && env[0]) ? env : "/usr/local/bin/freebsdx:/usr/local/bin/xserver";
    size_t start = 0;
    while (start <= list.size()) {
        size_t colon = list.find(':', start);
        if (colon == std::string::npos) colon = list.size();
        std::string p = list.substr(start, colon - start);
        char real[PATH_MAX];
        if (!p.empty() && p[0] == '/') {
            g_allowed_given.push_back(p);
            if (::realpath(p.c_str(), real)) g_allowed.emplace_back(real);
        }
        start = colon + 1;
    }
}

// Root (tools, tests) or one of the allowed compositor binaries.
bool peer_allowed(int fd) {
    uid_t uid = static_cast<uid_t>(-1);
    gid_t gid = static_cast<gid_t>(-1);
    if (::getpeereid(fd, &uid, &gid) == 0 && uid == 0) return true;
    const std::string exe = peer::executable(fd);
    if (exe.empty()) return false;
    // What a path pointed at when xblued started, or points at now (a build's "out"
    // link may have moved to a new build since, and its desktop started from there).
    if (std::find(g_allowed.begin(), g_allowed.end(), exe) != g_allowed.end()) return true;
    for (const auto& p : g_allowed_given) {
        char real[PATH_MAX];
        if (::realpath(p.c_str(), real) && exe == real) return true;
    }
    return false;
}

// ── The controller ──────────────────────────────────────────────────────────

// XBLUED_TRACE=1: each command's opcode and each event's code and status byte on
// stderr (never their parameters: some carry link keys).
bool g_trace = false;

void trace_event(std::span<const uint8_t> p) {
    if (!g_trace || p.size() < 4 || p[0] != hci::kEventPkt) return;
    if (p[1] == hci::ev::CommandComplete && p.size() >= 7)
        std::fprintf(stderr, "xblued: < complete %04x status %02x\n", p[4] | (p[5] << 8), p[6]);
    else if (p[1] == hci::ev::CommandStatus && p.size() >= 7)
        std::fprintf(stderr, "xblued: < status %04x status %02x\n", p[5] | (p[6] << 8), p[3]);
    else
        std::fprintf(stderr, "xblued: < event %02x first byte %02x\n", p[1], p[3]);
}

class SocketHci final : public HciIo {
public:
    int fd = -1;
    int last_errno = 0;   // the last failed send's
    bool send(const hci::Packet& p) override {
        if (g_trace && p.size() >= 3) std::fprintf(stderr, "xblued: > command %04x\n", p[1] | (p[2] << 8));
        if (fd < 0) return false;
        if (::send(fd, p.data(), p.size(), 0) == static_cast<ssize_t>(p.size())) return true;
        last_errno = errno;
        return false;
    }
    void initNode() override {
        if (fd < 0 || g_fake_hci_fd >= 0) return;
        if (::ioctl(fd, SIOC_HCI_RAW_NODE_INIT) != 0)
            std::fprintf(stderr, "xblued: can't mark %s ready: %s\n", g_node.c_str(), std::strerror(errno));
        connectVoiceHook();
    }

    // The kernel's voice (SCO) sockets wired to the adapter: rc.d/bluetooth wires its
    // data (L2CAP) and raw sockets, not these, and a headset's microphone comes over
    // them ("No route to host" without). As `ngctl connect ubt0hci: btsock_sco: sco ubt0`;
    // already wired is fine.
    void connectVoiceHook() {
        if (!g_node.ends_with("hci")) return;
        int cs = -1;
        if (::NgMkSockNode(nullptr, &cs, nullptr) != 0) {
            std::fprintf(stderr, "xblued: no netgraph socket: %s\n", std::strerror(errno));
            return;
        }
        ngm_connect c{};
        std::strncpy(c.path, "btsock_sco:", sizeof(c.path) - 1);
        std::strncpy(c.ourhook, "sco", sizeof(c.ourhook) - 1);
        const std::string peer = g_node.substr(0, g_node.size() - 3);   // ubt0hci → ubt0
        std::strncpy(c.peerhook, peer.c_str(), sizeof(c.peerhook) - 1);
        const std::string path = g_node + ":";
        if (::NgSendMsg(cs, path.c_str(), NGM_GENERIC_COOKIE, NGM_CONNECT, &c, sizeof(c)) < 0 && errno != EEXIST)
            std::fprintf(stderr, "xblued: can't wire %s's voice sockets: %s\n", g_node.c_str(), std::strerror(errno));
        ::close(cs);
    }
};

// Open the adapter's raw HCI socket and let every event through to us.
int open_adapter() {
    if (g_fake_hci_fd >= 0) return ::dup(g_fake_hci_fd);
    const int s = bt_devopen(g_node.c_str());
    if (s < 0) return -1;
    struct bt_devfilter f{};
    bt_devfilter_pkt_set(&f, NG_HCI_EVENT_PKT);
    for (int e = 1; e < 256; ++e) bt_devfilter_evt_set(&f, static_cast<uint8_t>(e));
    if (bt_devfilter(s, &f, nullptr) != 0) {
        std::fprintf(stderr, "xblued: can't set the HCI filter on %s: %s\n", g_node.c_str(), std::strerror(errno));
        bt_devclose(s);
        return -1;
    }
    return s;
}

std::string local_name() {
    char host[256] = {};
    if (::gethostname(host, sizeof(host) - 1) != 0 || !host[0]) return "FreeBSD-X";
    std::string h = host;
    if (auto dot = h.find('.'); dot != std::string::npos) h.resize(dot);
    return h;
}

// ── Device database ─────────────────────────────────────────────────────────

void load_db(Adapter& ad) {
    std::ifstream in(g_db_path);
    if (!in) return;
    std::stringstream ss;
    ss << in.rdbuf();
    for (auto& d : parseDeviceDb(ss.str())) ad.addKnown(std::move(d));
}

std::set<std::string> g_in_db;   // the addresses in the saved list

bool save_db(const Adapter& ad) {
    const std::string dir = g_db_path.substr(0, g_db_path.rfind('/'));
    if (!dir.empty()) (void)::mkdir(dir.c_str(), 0700);
    // 0600 from the start: it holds the link keys.
    const std::string tmp = g_db_path + ".tmp";
    (void)::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const std::string text = formatDeviceDb(ad.devices());
    size_t off = 0;
    while (off < text.size()) {
        const ssize_t w = ::write(fd, text.data() + off, text.size() - off);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; ::close(fd); ::unlink(tmp.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) { ::unlink(tmp.c_str()); return false; }
    return ::rename(tmp.c_str(), g_db_path.c_str()) == 0;
}

// ── Wire ────────────────────────────────────────────────────────────────────

struct Client {
    bool peer_ok = false;
};
std::map<int, Client> g_clients;

void send_msg(int fd, Reply kind, uint32_t serial, int32_t result, const void* payload = nullptr, uint32_t len = 0) {
    std::vector<uint8_t> buf(sizeof(Header) + len);
    Header h{kMagic, kVersion, static_cast<uint16_t>(kind), serial, result, len};
    std::memcpy(buf.data(), &h, sizeof(h));
    if (len) std::memcpy(buf.data() + sizeof(h), payload, len);
    (void)::send(fd, buf.data(), buf.size(), MSG_NOSIGNAL | MSG_EOR);
}

void push_all(Reply kind, const void* payload, uint32_t len) {
    for (const auto& [fd, c] : g_clients)
        if (c.peer_ok) send_msg(fd, kind, kPushSerial, 0, payload, len);
}

AdapterInfo adapter_info(const Adapter& ad) {
    AdapterInfo a{};
    a.present = ad.present();
    a.powered = ad.powered();
    a.discovering = ad.discovering();
    std::memcpy(a.addr, ad.address().b.data(), 6);
    std::strncpy(a.name, ad.present() ? ad.node().c_str() : "", sizeof(a.name) - 1);
    return a;
}

DeviceInfo device_info(const Device& d) {
    DeviceInfo i{};
    std::memcpy(i.addr, d.addr.b.data(), 6);
    i.flags = static_cast<uint8_t>((d.paired ? kDevPaired : 0) | (d.connected ? kDevConnected : 0) |
                                   (d.in_range ? kDevInRange : 0) | (d.rssi ? kDevHasRssi : 0));
    i.rssi = d.rssi.value_or(0);
    i.cod = d.cod;
    std::strncpy(i.name, d.name.c_str(), sizeof(i.name) - 1);
    return i;
}

// One request. false = close the connection (bad framing).
bool dispatch(int fd, Client& c, Adapter& ad, const uint8_t* buf, size_t n) {
    if (n < sizeof(Header)) return false;
    Header h{};
    std::memcpy(&h, buf, sizeof(h));
    if (h.magic != kMagic || h.version != kVersion || sizeof(Header) + h.len != n) {
        send_msg(fd, Reply::Error, h.serial, -EINVAL);
        return false;
    }
    const uint8_t* payload = buf + sizeof(Header);
    const auto op = static_cast<Opcode>(h.kind);
    if (op == Opcode::Hello) {
        send_msg(fd, Reply::Welcome, h.serial, c.peer_ok ? kCapDiscovery | kCapPairing : 0);
        return true;
    }
    if (!c.peer_ok) {
        send_msg(fd, Reply::Error, h.serial, -EPERM);
        return true;
    }
    const int64_t now = now_ms();
    switch (op) {
    case Opcode::GetState: {
        AdapterInfo a = adapter_info(ad);
        send_msg(fd, Reply::State, h.serial, 0, &a, sizeof(a));
        break;
    }
    case Opcode::SetPowered:
        if (h.len != 1) { send_msg(fd, Reply::Error, h.serial, -EINVAL); break; }
        send_msg(fd, Reply::Result, h.serial, ad.setPowered(payload[0] != 0, now));
        break;
    case Opcode::StartDiscovery:
        send_msg(fd, Reply::Result, h.serial, ad.startDiscovery(now));
        break;
    case Opcode::StopDiscovery:
        send_msg(fd, Reply::Result, h.serial, ad.stopDiscovery(now));
        break;
    case Opcode::ListDevices: {
        // Paired first, then the rest; as many as fit in one datagram.
        std::vector<DeviceInfo> out;
        for (int pass = 0; pass < 2; ++pass)
            for (const auto& [a, d] : ad.devices())
                if (d.paired == (pass == 0) && out.size() < kMaxDevicesPerReply) out.push_back(device_info(d));
        send_msg(fd, Reply::Devices, h.serial, static_cast<int32_t>(out.size()), out.data(),
                 static_cast<uint32_t>(out.size() * sizeof(DeviceInfo)));
        break;
    }
    case Opcode::Pair:
    case Opcode::Connect:
    case Opcode::Disconnect: {
        if (h.len != 6) { send_msg(fd, Reply::Error, h.serial, -EINVAL); break; }
        hci::BdAddr a;
        std::memcpy(a.b.data(), payload, 6);
        const int32_t r = op == Opcode::Pair ? ad.pair(a, now) : op == Opcode::Connect ? ad.connect(a, now)
                                                                                       : ad.disconnect(a, now);
        // (Paired anew, it's asked again what it is. Linked already, but not in use: now it is.)
        if (r == 0 && op == Opcode::Pair) g_hid->forget(a);
        if (op == Opcode::Disconnect) g_hid->leave(a);
        if (const auto it = ad.devices().find(a); r == 0 && op == Opcode::Connect && it != ad.devices().end()) g_hid->connectTo(it->second);
        std::fprintf(stderr, "xblued: %s %s: %d\n", op == Opcode::Pair ? "pair" : op == Opcode::Connect ? "connect" : "disconnect",
                     a.str().c_str(), r);
        send_msg(fd, Reply::Result, h.serial, r);
        break;
    }
    case Opcode::Forget: {
        if (h.len != 6) { send_msg(fd, Reply::Error, h.serial, -EINVAL); break; }
        hci::BdAddr a;
        std::memcpy(a.b.data(), payload, 6);
        const bool was_paired = ad.devices().contains(a) && ad.devices().at(a).paired;
        g_hid->forget(a);
        (void)ad.disconnect(a, now);       // (a link left up was still in use by one no longer known)
        if (!ad.forget(a)) { send_msg(fd, Reply::Result, h.serial, -ENOENT); break; }
        if (was_paired && !save_db(ad))
            std::fprintf(stderr, "xblued: can't write %s: %s\n", g_db_path.c_str(), std::strerror(errno));
        send_msg(fd, Reply::Result, h.serial, 0);
        break;
    }
    default:
        send_msg(fd, Reply::Error, h.serial, -ENOSYS);
        break;
    }
    return true;
}

std::string socket_path() {
    if (const char* env = ::getenv(kSocketPathEnv); env && env[0]) return env;
    return kDefaultSocketPath;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--input") == 0) {
        const auto a = hci::BdAddr::parse(argv[2]);
        return a ? HidLink(*a, std::strcmp(argv[3], "came") == 0, argv[4]).run() : 1;
    }
    const std::string path = socket_path();
    load_allowed(::getenv("XBLUED_COMPOSITOR"));
    if (const char* t = ::getenv("XBLUED_TRACE"); t && t[0] == '1') g_trace = true;
    if (const char* p = ::getenv("XBLUED_DB"); p && p[0] == '/') g_db_path = p;
    if (const char* p = ::getenv("XBLUED_NODE"); p && p[0]) g_node = p;
    if (const char* p = ::getenv("XBLUED_FAKE_HCI_FD"); p && p[0]) {
        g_fake_hci_fd = std::atoi(p);
        g_node = "fake0hci";
        if (const char* f = ::getenv("XBLUED_FAKE_HID"); f && f[0] == '/') g_fake_hid = f;
    }
    static char* empty_env[] = {nullptr};
    environ = empty_env;

    ::signal(SIGPIPE, SIG_IGN);
    if (::pipe2(g_sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) { std::perror("xblued: pipe"); return 1; }
    {
        struct sigaction sa{};
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGINT, &sa, nullptr);
    }

    const int lfd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd < 0) { std::perror("xblued: socket"); return 1; }
    ::unlink(path.c_str());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) { std::fprintf(stderr, "xblued: socket path too long\n"); return 1; }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { std::perror("xblued: bind"); return 1; }
    ::chmod(path.c_str(), 0666);          // who may use it is checked per connection
    if (::listen(lfd, 8) != 0) { std::perror("xblued: listen"); return 1; }

    SocketHci io;
    Adapter ad(io, Callbacks{
        [&] { AdapterInfo a = adapter_info(ad); push_all(Reply::AdapterChanged, &a, sizeof(a)); },
        [&](const Device& d) { DeviceInfo i = device_info(d); push_all(Reply::DeviceFound, &i, sizeof(i)); },
        [&] { push_all(Reply::DiscoveryDone, nullptr, 0); },
        [&](const Device& d) {
            DeviceInfo i = device_info(d);
            push_all(Reply::DeviceChanged, &i, sizeof(i));
            // Saved when a paired one changes, and when one in the saved list isn't
            // paired any more (its key dropped: gone from the list for good).
            const bool listed = g_in_db.contains(d.addr.str());
            if (d.paired) g_in_db.insert(d.addr.str()); else g_in_db.erase(d.addr.str());
            if ((d.paired || listed) && !save_db(ad))
                std::fprintf(stderr, "xblued: can't write %s: %s\n", g_db_path.c_str(), std::strerror(errno));
        },
        [&](const hci::BdAddr& a, int32_t result) {
            std::fprintf(stderr, "xblued: pairing with %s: %s\n", a.str().c_str(), result == 0 ? "done" : std::strerror(-result));
            if (const auto it = ad.devices().find(a); result == 0 && it != ad.devices().end())
                std::fprintf(stderr, "xblued: %s (%s) is %s (class %06x)\n", a.str().c_str(), it->second.name.c_str(),
                             HidHost::isInput(it->second) ? "a keyboard, mouse or the like" : Adapter::isAudio(it->second) ? "for sound" : "neither a keyboard, a mouse nor for sound",
                             it->second.cod);
            // (Its link was encrypted already: nothing more will be said of it.)
            if (const auto it = ad.devices().find(a); result == 0 && g_hid && it != ad.devices().end()) g_hid->connectTo(it->second);
            for (const auto& [fd, c] : g_clients)
                if (c.peer_ok) send_msg(fd, Reply::PairingDone, kPushSerial, result, a.b.data(), 6);
        },
        [&](const hci::BdAddr& a, const std::string& code) {
            CodeInfo c{};
            std::memcpy(c.addr, a.b.data(), 6);
            std::memcpy(c.code, code.data(), std::min(code.size(), sizeof(c.code) - 1));
            for (const auto& [fd, cl] : g_clients)
                if (cl.peer_ok) send_msg(fd, Reply::PairingCode, kPushSerial, 0, &c, sizeof(c));
        },
        [&](const Device& d) { if (g_hid) g_hid->onLink(d); },
    });
    HidHost hid(ad, g_db_path.substr(0, g_db_path.rfind('/')), g_fake_hid);
    g_hid = &hid;
    // (With a made-up controller and no made-up devices, the computer's own radio isn't touched.)
    const bool inputs = g_fake_hci_fd < 0 || !g_fake_hid.empty();
    load_db(ad);
    for (const auto& [a, d] : ad.devices()) if (d.paired) g_in_db.insert(a.str());

    int64_t next_try = 0;
    auto try_adapter = [&](int64_t now) {
        if (io.fd >= 0 || now < next_try) return;
        next_try = now + kRetryAdapterMs;
        const int s = open_adapter();
        if (s < 0) return;
        io.fd = s;
        std::fprintf(stderr, "xblued: adapter %s up\n", g_node.c_str());
        ad.attach(g_node, local_name(), now);
        if (inputs) hid.open();
    };
    auto lose_adapter = [&] {
        if (io.fd < 0) return;
        ::close(io.fd);
        io.fd = -1;
        const int why = std::exchange(io.last_errno, 0);
        // Not root: the controller's there, but its commands that change it are
        // refused (ng_btsocket lets anyone read it and look round, no more). Said
        // once, then tried again slowly: not "up, gone" every few seconds.
        if (why == EPERM || why == EACCES) {
            static bool said = false;
            if (!said) std::fprintf(stderr, "xblued: %s refused its commands (%s): xblued runs as root\n", g_node.c_str(), std::strerror(why));
            said = true;
            next_try = now_ms() + 60000;
        } else {
            std::fprintf(stderr, "xblued: adapter %s gone%s%s\n", g_node.c_str(), why ? ": " : "", why ? std::strerror(why) : "");
        }
        ad.detach();
        hid.close();
    };

    std::fprintf(stderr, "xblued: listening on %s\n", path.c_str());
    std::vector<pollfd> pfds;
    std::vector<int> conn_fds;
    for (;;) {
        const int64_t now = now_ms();
        try_adapter(now);
        ad.onTick(now);
        hid.onTick(now);
        if (io.fd >= 0 && !ad.present()) lose_adapter();      // a send failed

        pfds.clear();
        conn_fds.clear();
        pfds.push_back({lfd, POLLIN, 0});
        pfds.push_back({g_sig_pipe[0], POLLIN, 0});
        pfds.push_back({io.fd, POLLIN, 0});                   // -1 is ignored by poll
        for (const auto& [fd, c] : g_clients) { pfds.push_back({fd, POLLIN, 0}); conn_fds.push_back(fd); }
        std::vector<int> hid_fds;
        hid.fds(hid_fds);
        for (const int fd : hid_fds) pfds.push_back({fd, POLLIN, 0});

        int timeout = ad.pollTimeoutMs(now);
        if (const int h = hid.pollTimeoutMs(now); h >= 0) timeout = timeout < 0 ? h : std::min(timeout, h);
        if (io.fd < 0) {
            const int retry = static_cast<int>(std::max<int64_t>(0, next_try - now));
            timeout = (timeout < 0) ? retry : std::min(timeout, retry);
        }
        if (::poll(pfds.data(), pfds.size(), timeout) < 0) {
            if (errno == EINTR) continue;
            std::perror("xblued: poll");
            return 1;
        }
        const int64_t t = now_ms();

        if (pfds[1].revents & POLLIN) {
            std::fprintf(stderr, "xblued: stopping\n");
            hid.close();
            for (const auto& [fd, c] : g_clients) ::close(fd);
            if (io.fd >= 0) ::close(io.fd);
            ::unlink(path.c_str());
            return 0;
        }

        if (io.fd >= 0 && pfds[2].revents) {
            uint8_t pkt[1024];
            const ssize_t n = ::recv(io.fd, pkt, sizeof(pkt), 0);
            if (n > 0) {
                trace_event(std::span<const uint8_t>(pkt, static_cast<size_t>(n)));
                ad.onPacket(std::span<const uint8_t>(pkt, static_cast<size_t>(n)), t);
            }
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) lose_adapter();
        }

        // (Looked up again each time: one that's ready may have ended another.)
        for (size_t i = 0; i < hid_fds.size(); ++i) {
            std::vector<int> still;
            hid.fds(still);
            if (pfds[3 + conn_fds.size() + i].revents && std::find(still.begin(), still.end(), hid_fds[i]) != still.end()) hid.ready(hid_fds[i], t);
        }

        for (size_t i = 0; i < conn_fds.size(); ++i) {
            const int fd = conn_fds[i];
            if (!pfds[3 + i].revents) continue;
            uint8_t buf[kMaxMessage];
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            auto it = g_clients.find(fd);
            if (n <= 0 || it == g_clients.end() || !dispatch(fd, it->second, ad, buf, static_cast<size_t>(n))) {
                g_clients.erase(fd);
                ::close(fd);
            }
        }

        if (pfds[0].revents & POLLIN) {
            const int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd >= 0) {
                Client c;
                c.peer_ok = peer_allowed(cfd);
                if (!c.peer_ok) std::fprintf(stderr, "xblued: refusing a client that isn't the compositor\n");
                g_clients[cfd] = c;
            }
        }
    }
}
