// xblued smoke test: the real daemon, the real client, and this test playing
// the Bluetooth controller over a socketpair (XBLUED_FAKE_HCI_FD). Covers the
// bring-up, state, the device database, discovery with names (EIR and remote
// name request), pairing (keys kept, others refused), forget, power, losing the
// adapter, the compositor-only check (a moved link included), and a clean stop. Plain exit-code test. Daemon path = argv[1].

#include "xserver/hci.h"
#include "xserver/xblued_client.h"
#include "xserver/xblued_protocol.h"

#include <dev/evdev/input.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver;
using namespace fbx::xserver::xblued;
using hci::BdAddr;
using hci::Packet;

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

std::string g_dir, g_sock, g_db, g_hid_dir;
int g_ctrl = -1;            // our end of the controller socketpair

Packet event(uint8_t code, std::vector<uint8_t> params) {
    Packet p{hci::kEventPkt, code, static_cast<uint8_t>(params.size())};
    p.insert(p.end(), params.begin(), params.end());
    return p;
}
void emit(const Packet& p) { (void)::send(g_ctrl, p.data(), p.size(), MSG_EOR); }
void complete(uint16_t opc, std::vector<uint8_t> ret = {0}) {
    std::vector<uint8_t> p{1, static_cast<uint8_t>(opc), static_cast<uint8_t>(opc >> 8)};
    p.insert(p.end(), ret.begin(), ret.end());
    emit(event(hci::ev::CommandComplete, p));
}
void status(uint16_t opc, uint8_t st = 0) {
    emit(event(hci::ev::CommandStatus, {st, 1, static_cast<uint8_t>(opc), static_cast<uint8_t>(opc >> 8)}));
}

// The next command the daemon sends to the "controller" (opcode), or 0.
uint16_t nextCommand(Packet* out = nullptr, int timeout_ms = 3000) {
    pollfd p{g_ctrl, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) <= 0) return 0;
    uint8_t buf[512];
    const ssize_t n = ::recv(g_ctrl, buf, sizeof(buf), 0);
    if (n < 4 || buf[0] != hci::kCommandPkt) return 0;
    if (out) out->assign(buf, buf + n);
    return static_cast<uint16_t>(buf[1] | (buf[2] << 8));
}

std::string self_exe() {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    char path[PATH_MAX];
    size_t len = sizeof(path);
    if (::sysctl(mib, 4, path, &len, nullptr, 0) != 0) return "";
    return path;
}

pid_t start_daemon(const char* daemon, const std::string& compositors, int hci_fd) {
    ::unlink(g_sock.c_str());
    const pid_t pid = ::fork();
    if (pid == 0) {
        // Only the daemon's end: with ours open too, closing it in the test
        // would never look like the adapter going away.
        ::close(g_ctrl);
        ::setenv("XBLUED_SOCK", g_sock.c_str(), 1);
        ::setenv("XBLUED_DB", g_db.c_str(), 1);
        ::setenv("XBLUED_COMPOSITOR", compositors.c_str(), 1);
        ::setenv("XBLUED_FAKE_HCI_FD", std::to_string(hci_fd).c_str(), 1);
        if (!g_hid_dir.empty()) ::setenv("XBLUED_FAKE_HID", g_hid_dir.c_str(), 1);
        ::execl(daemon, daemon, nullptr);
        _exit(127);
    }
    for (int i = 0; i < 100 && ::access(g_sock.c_str(), F_OK) != 0; ++i) ::usleep(20000);
    return pid;
}

int stop_daemon(pid_t pid) {
    ::kill(pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 100; ++i) {
        if (::waitpid(pid, &st, WNOHANG) == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        ::usleep(20000);
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &st, 0);
    return -2;
}

// Wait for a push of this kind (pumping the client), up to timeout_ms.
std::optional<Message> waitPush(Client& c, Reply kind, int timeout_ms = 3000) {
    for (int waited = 0; waited <= timeout_ms; waited += 10) {
        c.pump();
        while (auto m = c.nextPush())
            if (m->hdr.kind == static_cast<uint16_t>(kind)) return m;
        pollfd p{c.fd(), POLLIN, 0};
        ::poll(&p, 1, 10);
    }
    return std::nullopt;
}

const BdAddr kPaired = *BdAddr::parse("00:1A:7D:DA:71:13");
const BdAddr kKeys   = *BdAddr::parse("AC:DE:48:00:11:22");
const BdAddr kPhones = *BdAddr::parse("F0:F0:F0:00:00:01");

Packet eirHit(const BdAddr& a, int8_t rssi, const std::string& name, uint32_t cod) {
    std::vector<uint8_t> p{1};
    p.insert(p.end(), a.b.begin(), a.b.end());
    p.insert(p.end(), {1, 0, static_cast<uint8_t>(cod), static_cast<uint8_t>(cod >> 8),
                       static_cast<uint8_t>(cod >> 16), 0x34, 0x12, static_cast<uint8_t>(rssi)});
    std::vector<uint8_t> eir(240, 0);
    eir[0] = static_cast<uint8_t>(name.size() + 1);
    eir[1] = 0x09;
    std::memcpy(eir.data() + 2, name.data(), name.size());
    p.insert(p.end(), eir.begin(), eir.end());
    return event(hci::ev::ExtendedInquiryResult, p);
}
Packet rssiHit(const BdAddr& a, int8_t rssi, uint32_t cod) {
    std::vector<uint8_t> p{1};
    p.insert(p.end(), a.b.begin(), a.b.end());
    p.insert(p.end(), {1, 0, static_cast<uint8_t>(cod), static_cast<uint8_t>(cod >> 8),
                       static_cast<uint8_t>(cod >> 16), 0x78, 0x56, static_cast<uint8_t>(rssi)});
    return event(hci::ev::InquiryResultWithRssi, p);
}

std::string read_file(const std::string& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ── Keyboards and mice ──────────────────────────────────────────────────────
// This test is the device too, and /dev/uinput: sockets in a folder (XBLUED_FAKE_HID).

int listenAt(const std::string& name) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::snprintf(a.sun_path, sizeof(a.sun_path), "%s/%s", g_hid_dir.c_str(), name.c_str());
    ::unlink(a.sun_path);
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && ::listen(s, 4) == 0);
    CHECK(::chmod(a.sun_path, 0777) == 0);       // (as root: the device's process is nobody by then)
    return s;
}
bool readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, ms) == 1;
}
// XBLUED_TEST_UINPUT=1, as root in a virtual machine: the real /dev/uinput, and what the
// desktop would read from it.
const bool g_real = std::getenv("XBLUED_TEST_UINPUT") != nullptr;
int eventDevice(const std::string& name) {
    for (int t = 0; t < 250; ++t, ::usleep(20000))
        for (int i = 0; i < 32; ++i) {
            const int fd = ::open(("/dev/input/event" + std::to_string(i)).c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            char is[128] = {};
            if (fd >= 0 && ::ioctl(fd, EVIOCGNAME(sizeof(is) - 1), is) >= 0 && name == is) return fd;
            if (fd >= 0) ::close(fd);
        }
    std::fprintf(stderr, "no input device called %s\n", name.c_str());
    return -1;
}
int accepted(int s) { return readable(s, 5000) ? ::accept4(s, nullptr, nullptr, SOCK_CLOEXEC) : -1; }
// As a device connecting by itself; the first message is its address.
int comes(const BdAddr& a, int psm) {
    sockaddr_un to{};
    to.sun_family = AF_UNIX;
    std::snprintf(to.sun_path, sizeof(to.sun_path), "%s/host-%d", g_hid_dir.c_str(), psm);
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0);
    CHECK(::send(s, a.b.data(), 6, MSG_EOR) == 6);
    return s;
}
bool closed(int fd, int ms = 5000) {
    char b[64];
    (void)::fcntl(fd, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < 20 && readable(fd, ms); ++i)
        if (::read(fd, b, sizeof(b)) <= 0) return true;
        else if (!g_real) return false;                      // (the real one passes on the keys let go first)
    return false;
}
void says(int fd, std::vector<uint8_t> b) { CHECK(::send(fd, b.data(), b.size(), MSG_EOR | MSG_NOSIGNAL) == static_cast<ssize_t>(b.size())); }
// What came to an input device, as "type:code:value …" ("" within the time: nothing).
std::string got(int fd, int ms = 5000) {
    if (!readable(fd, ms)) return "";
    input_event e[32];
    const ssize_t n = ::read(fd, e, sizeof(e));
    if (n <= 0) return "closed";
    std::string s;
    for (ssize_t i = 0; i < n / static_cast<ssize_t>(sizeof(e[0])); ++i)
        s += (i ? " " : "") + std::to_string(e[i].type) + ":" + std::to_string(e[i].code) + ":" + std::to_string(e[i].value);
    return s;
}

void keyboardsAndMice(const char* daemon, const std::string& me) {
    const BdAddr kIt = *BdAddr::parse("AC:DE:48:00:11:22"), kNobody = *BdAddr::parse("66:66:66:00:00:01");
    g_hid_dir = g_dir + "/hid";
    CHECK(::mkdir(g_hid_dir.c_str(), 0711) == 0 && ::chmod(g_hid_dir.c_str(), 0711) == 0);
    if (::geteuid() == 0) ::chmod(g_dir.c_str(), 0711);
    ::unlink(g_db.c_str());
    int sp[2];
    CHECK(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0);
    g_ctrl = sp[0];
    // Report 1: held keys, six keys, and lamps. Report 2: a mouse's buttons, x, y and wheel.
    const std::vector<uint8_t> d = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x05, 0x08, 0x19, 0x01, 0x29, 0x03, 0x95, 0x03, 0x91, 0x02, 0x95, 0x05, 0x91, 0x01,
        0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x08, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06, 0xC0, 0xC0};
    {
        std::ofstream f(g_hid_dir + "/sdp", std::ios::binary);
        const uint8_t head[] = {0x35, static_cast<uint8_t>(d.size() + 6), 0x35, static_cast<uint8_t>(d.size() + 4), 0x08, 0x22, 0x25, static_cast<uint8_t>(d.size())};
        f.write(reinterpret_cast<const char*>(head), sizeof(head));
        f.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
    }
    ::chmod((g_hid_dir + "/sdp").c_str(), 0644);
    std::ofstream(g_hid_dir + "/sdp-starts", std::ios::binary).write("\x28\x00", 2);      // (it waits to be called)
    ::chmod((g_hid_dir + "/sdp-starts").c_str(), 0644);
    const int control = listenAt("device-17"), interrupt = listenAt("device-19"), keys = g_real ? -1 : listenAt("uinput-keyboard"), mouse = g_real ? -1 : listenAt("uinput-mouse");
    const auto keyboardThere = [&] { return g_real ? eventDevice("Desk Keys Keyboard") : accepted(keys); };
    const auto mouseThere = [&] { return g_real ? eventDevice("Desk Keys Mouse") : accepted(mouse); };
    const pid_t pid = start_daemon(daemon, me, sp[1]);
    ::close(sp[1]);
    uint16_t opc;
    while ((opc = nextCommand(nullptr, 500)) != 0) complete(opc);
    auto c = Client::connect(g_sock);
    CHECK(c != nullptr);
    if (!c) { stop_daemon(pid); return; }
    const auto about = [&](const BdAddr& a, uint8_t code, std::vector<uint8_t> pre, std::vector<uint8_t> more = {}) {
        pre.insert(pre.end(), a.b.begin(), a.b.end());
        pre.insert(pre.end(), more.begin(), more.end());
        emit(event(code, pre));
    };

    // Found, paired: we connect to it, once its link is encrypted and not before.
    CHECK(c->startDiscovery() == 0);
    CHECK(nextCommand() == hci::op::Inquiry);
    status(hci::op::Inquiry);
    emit(eirHit(kIt, -45, "Desk Keys", 0x0025C0));
    CHECK(waitPush(*c, Reply::DeviceFound).has_value());
    emit(event(hci::ev::InquiryComplete, {0}));
    CHECK(waitPush(*c, Reply::DiscoveryDone).has_value());
    CHECK(c->pair(kIt.b.data()) == 0);
    CHECK(nextCommand() == hci::op::CreateConnection);
    status(hci::op::CreateConnection);
    about(kIt, hci::ev::ConnectionComplete, {0, 0x2B, 0x00}, {0x01, 0x00});
    CHECK(nextCommand() == hci::op::AuthenticationRequested);
    status(hci::op::AuthenticationRequested);
    about(kIt, hci::ev::UserPasskeyNotification, {}, {0x40, 0xE2, 0x01, 0x00});
    const auto code = waitPush(*c, Reply::PairingCode);
    CHECK(code && code->payload.size() == sizeof(CodeInfo) && std::strcmp(reinterpret_cast<const char*>(code->payload.data()) + 6, "123456") == 0);
    about(kIt, hci::ev::LinkKeyNotification, {}, std::vector<uint8_t>(17, 4));
    emit(event(hci::ev::AuthenticationComplete, {0, 0x2B, 0x00}));
    CHECK(nextCommand() == hci::op::SetConnectionEncryption);
    status(hci::op::SetConnectionEncryption);
    CHECK(!readable(control, 300));
    emit(event(hci::ev::EncryptionChange, {0, 0x2B, 0x00, 1}));
    int ctl = accepted(control), in = accepted(interrupt), k = keyboardThere(), m = mouseThere();
    CHECK(k >= 0 && m >= 0 && ctl >= 0 && in >= 0);
    if (g_real) {
        char line[256] = {};
        FILE* ps = ::popen("ps -axww -o user= -o command= | grep -- '--inpu[t]'", "r");
        CHECK(ps && std::fgets(line, sizeof(line), ps) && std::strncmp(line, "nobody ", 7) == 0);
        std::fprintf(stderr, "the device's process: %s", line);
        if (ps) ::pclose(ps);
    }
    says(in, {0xA1, 1, 0x02, 0x04, 0, 0, 0, 0, 0});                          // Shift and A
    CHECK(got(k) == "1:30:1 1:42:1 0:0:0");
    says(in, {0xA1, 2, 0x01, 5, 0xFD, 1});                                   // left button, 5 right, 3 up, wheel
    CHECK(got(m) == "1:272:1 2:0:5 2:1:-3 2:8:1 0:0:0");
    // Caps Lock's lamp, all of them told at once as libinput does. (Read from uinput, each is
    // the one before it: FreeBSD's uinput_enqueue_event writes a place too far on. So a lamp
    // told last, and alone, would come with the next.)
    input_event lamps[4] = {};
    const uint16_t which[] = {LED_NUML, LED_CAPSL, LED_SCROLLL};
    for (int i = 0; i < 3; ++i) { lamps[i].type = EV_LED; lamps[i].code = which[i]; lamps[i].value = which[i] == LED_CAPSL; }
    CHECK((g_real ? ::write(k, lamps, sizeof(lamps)) : ::send(k, lamps, sizeof(lamps), MSG_EOR)) == static_cast<ssize_t>(sizeof(lamps)));
    uint8_t b[64] = {};
    while (b[2] != 0x02 && readable(in, 5000))                               // (it may hear of them one by one)
        if (::recv(in, b, sizeof(b), 0) != 3 || b[0] != 0xA2 || b[1] != 1) break;
    CHECK(b[0] == 0xA2 && b[1] == 1 && b[2] == 0x02);
    // Gone, with keys held: its input devices go too.
    emit(event(hci::ev::DisconnectionComplete, {0, 0x2B, 0x00, 0x13}));
    CHECK(closed(k) && closed(m) && closed(in));
    for (int fd : {k, m, ctl, in}) ::close(fd);
    const std::string kept = g_dir + "/hid-ACDE48001122";
    struct stat st{};
    CHECK(::stat(kept.c_str(), &st) == 0 && st.st_size == static_cast<off_t>(1 + d.size()) && (st.st_mode & 0777) == 0600);

    // It connects by itself, and says no more what it is. What it types before its link is
    // encrypted is nobody's; we ask it to prove its key.
    ::unlink((g_hid_dir + "/sdp").c_str());
    const auto linked = [&](const BdAddr& a, uint8_t handle) { about(a, hci::ev::ConnectionComplete, {0, handle, 0x00}, {0x01, 0x00}); };
    linked(kIt, 0x2C);
    ::usleep(100000);
    ctl = comes(kIt, 17);
    in = comes(kIt, 19);
    CHECK(nextCommand() == hci::op::AuthenticationRequested);
    status(hci::op::AuthenticationRequested);
    CHECK(!readable(keys, 300));
    emit(event(hci::ev::AuthenticationComplete, {0, 0x2C, 0x00}));
    CHECK(nextCommand() == hci::op::SetConnectionEncryption);
    status(hci::op::SetConnectionEncryption);
    emit(event(hci::ev::EncryptionChange, {0, 0x2C, 0x00, 1}));
    k = keyboardThere();
    m = mouseThere();
    says(in, {0xA1, 1, 0x00, 0x90, 0, 0, 0, 0, 0});                          // the Korean key
    CHECK(got(k) == "1:122:1 0:0:0");
    CHECK(!readable(control, 0));                                            // (not connected to as well)
    // Its encryption ends: so does it.
    emit(event(hci::ev::EncryptionChange, {0, 0x2C, 0x00, 0}));
    CHECK(closed(k) && closed(in));
    emit(event(hci::ev::DisconnectionComplete, {0, 0x2C, 0x00, 0x13}));
    for (int fd : {k, m, ctl, in}) ::close(fd);

    // One that isn't paired is refused at once; one in the keyboard's name, that can't prove
    // it, is disconnected, and nothing it typed came through.
    linked(kNobody, 0x2D);
    ::usleep(100000);
    ctl = comes(kNobody, 17);
    CHECK(closed(ctl));
    ::close(ctl);
    linked(kIt, 0x2E);
    ::usleep(100000);
    ctl = comes(kIt, 17);
    in = comes(kIt, 19);
    says(in, {0xA1, 1, 0x00, 0x04, 0, 0, 0, 0, 0});
    CHECK(nextCommand() == hci::op::AuthenticationRequested);
    status(hci::op::AuthenticationRequested);
    emit(event(hci::ev::AuthenticationComplete, {0x05, 0x2E, 0x00}));
    CHECK(nextCommand() == hci::op::Disconnect);
    status(hci::op::Disconnect);
    emit(event(hci::ev::DisconnectionComplete, {0, 0x2E, 0x00, 0x16}));
    CHECK(closed(in));
    CHECK(!readable(keys, 200));
    for (int fd : {ctl, in}) ::close(fd);

    // It waits to be called: it is, soon after it went, and used once its link is encrypted.
    // Disconnected by the user, it's left alone.
    ::unlink((g_hid_dir + "/sdp-starts").c_str());
    CHECK(nextCommand(nullptr, 4000) == hci::op::CreateConnection);
    status(hci::op::CreateConnection);
    linked(kIt, 0x2F);
    CHECK(nextCommand() == hci::op::AuthenticationRequested);
    status(hci::op::AuthenticationRequested);
    CHECK(!readable(control, 200));
    emit(event(hci::ev::AuthenticationComplete, {0, 0x2F, 0x00}));
    CHECK(nextCommand() == hci::op::SetConnectionEncryption);
    status(hci::op::SetConnectionEncryption);
    emit(event(hci::ev::EncryptionChange, {0, 0x2F, 0x00, 1}));
    ctl = accepted(control);
    in = accepted(interrupt);
    k = keyboardThere();
    m = mouseThere();
    says(in, {0xA1, 2, 0x00, 1, 0, 0});
    CHECK(got(m) == "2:0:1 0:0:0");
    CHECK(c->disconnect(kIt.b.data()) == 0);
    CHECK(nextCommand() == hci::op::Disconnect);
    status(hci::op::Disconnect);
    emit(event(hci::ev::DisconnectionComplete, {0, 0x2F, 0x00, 0x16}));
    CHECK(closed(in));
    for (int fd : {k, m, ctl, in}) ::close(fd);
    CHECK(nextCommand(nullptr, 2500) == 0);

    CHECK(c->forget(kIt.b.data()) == 0);
    CHECK(::access(kept.c_str(), F_OK) != 0);
    c.reset();
    CHECK(stop_daemon(pid) == 0);
    for (int fd : {control, interrupt, keys, mouse, g_ctrl}) ::close(fd);
    for (const char* f : {"host-17", "host-19", "device-17", "device-19", "uinput-keyboard", "uinput-mouse"}) ::unlink((g_hid_dir + "/" + f).c_str());
    CHECK(::rmdir(g_hid_dir.c_str()) == 0);
    g_hid_dir.clear();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <xblued>\n", argv[0]); return 2; }
    const char* daemon = argv[1];
    char tmpl[] = "/tmp/xblued-smoke.XXXXXX";
    if (!::mkdtemp(tmpl)) { std::perror("mkdtemp"); return 2; }
    g_dir = tmpl;
    g_sock = g_dir + "/xblued.sock";
    g_db = g_dir + "/devices";
    {
        std::ofstream db(g_db);
        db << "# test\n" << kPaired.str() << "\t002540\tOld Keyboard\n";
    }
    const std::string me = self_exe();
    CHECK(!me.empty());

    // ── Run 1: we are the compositor ────────────────────────────────────────
    int sp[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) != 0) { std::perror("socketpair"); return 2; }
    g_ctrl = sp[0];
    pid_t pid = start_daemon(daemon, me, sp[1]);
    ::close(sp[1]);

    // Bring-up: ten commands, one at a time.
    const uint16_t expect[] = {hci::op::Reset, hci::op::ReadBdAddr, hci::op::ReadLocalFeatures,
                               hci::op::ReadBufferSize, hci::op::WriteInquiryMode,
                               hci::op::SetEventMask, hci::op::WriteSimplePairingMode,
                               hci::op::WriteClassOfDevice, hci::op::WriteLocalName, hci::op::WriteScanEnable};
    for (uint16_t opc : expect) {
        const uint16_t got = nextCommand();
        CHECK(got == opc);
        if (got == hci::op::ReadBdAddr) complete(got, {0, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11});
        else complete(got);
    }

    auto c = Client::connect(g_sock);
    CHECK(c != nullptr);
    if (!c) { stop_daemon(pid); return 1; }
    CHECK(c->caps() & kCapDiscovery);
    CHECK(c->caps() & kCapPairing);

    auto st = c->state();
    CHECK(st && st->present && st->powered && !st->discovering);
    if (st) {
        BdAddr a;
        std::memcpy(a.b.data(), st->addr, 6);
        CHECK(a.str() == "11:22:33:44:55:66");
        CHECK(std::string(st->name) == "fake0hci");
    }

    auto devs = c->devices();
    CHECK(devs && devs->size() == 1);
    if (devs && !devs->empty()) {
        CHECK(std::string((*devs)[0].name) == "Old Keyboard");
        CHECK((*devs)[0].flags & kDevPaired);
    }

    // Discovery.
    CHECK(c->startDiscovery() == 0);
    Packet cmd;
    CHECK(nextCommand(&cmd) == hci::op::Inquiry);
    status(hci::op::Inquiry);
    auto ch = waitPush(*c, Reply::AdapterChanged);
    CHECK(ch && ch->payload.size() == sizeof(AdapterInfo) &&
          reinterpret_cast<const AdapterInfo*>(ch->payload.data())->discovering == 1);

    emit(eirHit(kKeys, -45, "MX Keys", 0x002540));
    auto f1 = waitPush(*c, Reply::DeviceFound);
    CHECK(f1 && std::string(reinterpret_cast<const DeviceInfo*>(f1->payload.data())->name) == "MX Keys");
    emit(rssiHit(kPhones, -71, 0x240404));
    auto f2 = waitPush(*c, Reply::DeviceFound);
    CHECK(f2 && reinterpret_cast<const DeviceInfo*>(f2->payload.data())->rssi == -71);

    emit(event(hci::ev::InquiryComplete, {0}));
    CHECK(waitPush(*c, Reply::DiscoveryDone).has_value());
    CHECK(nextCommand(&cmd) == hci::op::RemoteNameRequest);
    CHECK(cmd.size() >= 10 && std::memcmp(cmd.data() + 4, kPhones.b.data(), 6) == 0);
    status(hci::op::RemoteNameRequest);
    {
        std::vector<uint8_t> p{0};
        p.insert(p.end(), kPhones.b.begin(), kPhones.b.end());
        std::vector<uint8_t> name(248, 0);
        std::memcpy(name.data(), "WH-1000XM4", 10);
        p.insert(p.end(), name.begin(), name.end());
        emit(event(hci::ev::RemoteNameRequestComplete, p));
    }
    auto f3 = waitPush(*c, Reply::DeviceFound);
    CHECK(f3 && std::string(reinterpret_cast<const DeviceInfo*>(f3->payload.data())->name) == "WH-1000XM4");

    devs = c->devices();
    CHECK(devs && devs->size() == 3);
    if (devs && devs->size() == 3) {
        CHECK((*devs)[0].flags & kDevPaired);                 // paired first
        CHECK(!((*devs)[1].flags & kDevPaired) && ((*devs)[1].flags & kDevInRange));
    }

    // Pair with the headphones (Secure Simple Pairing, Just Works): kept, with the key.
    CHECK(c->pair(kPhones.b.data()) == 0);
    CHECK(nextCommand(&cmd) == hci::op::CreateConnection);
    CHECK(cmd.size() >= 10 && std::memcmp(cmd.data() + 4, kPhones.b.data(), 6) == 0);
    status(hci::op::CreateConnection);
    auto withAddr = [](uint8_t code, std::vector<uint8_t> pre, std::vector<uint8_t> more) {
        pre.insert(pre.end(), kPhones.b.begin(), kPhones.b.end());
        pre.insert(pre.end(), more.begin(), more.end());
        return event(code, pre);
    };
    emit(withAddr(hci::ev::ConnectionComplete, {0, 0x2A, 0x00}, {0x01, 0x00}));
    CHECK(nextCommand(&cmd) == hci::op::AuthenticationRequested && cmd.size() == 6 && cmd[4] == 0x2A);
    status(hci::op::AuthenticationRequested);
    emit(withAddr(hci::ev::LinkKeyRequest, {}, {}));
    CHECK(nextCommand() == hci::op::LinkKeyRequestNegativeReply);
    complete(hci::op::LinkKeyRequestNegativeReply);
    emit(withAddr(hci::ev::IoCapabilityRequest, {}, {}));
    CHECK(nextCommand(&cmd) == hci::op::IoCapabilityRequestReply && cmd.size() == 13 && cmd[10] == 0x03);
    complete(hci::op::IoCapabilityRequestReply);
    emit(withAddr(hci::ev::UserConfirmationRequest, {}, {0x40, 0xE2, 0x01, 0x00}));
    CHECK(nextCommand() == hci::op::UserConfirmationRequestReply);
    complete(hci::op::UserConfirmationRequestReply);
    emit(withAddr(hci::ev::SimplePairingComplete, {0}, {}));
    std::vector<uint8_t> key;
    for (int i = 0; i < 16; ++i) key.push_back(static_cast<uint8_t>(0x10 + i));
    key.push_back(4);
    emit(withAddr(hci::ev::LinkKeyNotification, {}, key));
    emit(event(hci::ev::AuthenticationComplete, {0, 0x2A, 0x00}));
    auto pd = waitPush(*c, Reply::PairingDone);
    CHECK(pd && pd->hdr.result == 0 && pd->payload.size() == 6 &&
          std::memcmp(pd->payload.data(), kPhones.b.data(), 6) == 0);
    CHECK(nextCommand() == hci::op::SetConnectionEncryption);
    status(hci::op::SetConnectionEncryption);
    {
        const std::string db = read_file(g_db);
        CHECK(db.find(kPhones.str() + "\t240404\tWH-1000XM4\t101112131415161718191a1b1c1d1e1f:4\n") != std::string::npos);
        struct stat sb{};
        CHECK(::stat(g_db.c_str(), &sb) == 0 && (sb.st_mode & 0777) == 0600);
    }
    devs = c->devices();
    CHECK(devs && devs->size() == 3);
    if (devs) {
        int paired = 0;
        for (const auto& d : *devs)
            if ((d.flags & kDevPaired) && (d.flags & kDevConnected)) ++paired;
        CHECK(paired == 1);
    }
    // Next connection, the key is given back; a device nobody asked about is refused.
    emit(withAddr(hci::ev::LinkKeyRequest, {}, {}));
    CHECK(nextCommand(&cmd) == hci::op::LinkKeyRequestReply && cmd.size() == 26 && cmd[10] == 0x10);
    complete(hci::op::LinkKeyRequestReply);
    {
        std::vector<uint8_t> p(kKeys.b.begin(), kKeys.b.end());
        emit(event(hci::ev::IoCapabilityRequest, p));
        CHECK(nextCommand() == hci::op::IoCapabilityRequestNegativeReply);
        complete(hci::op::IoCapabilityRequestNegativeReply);
    }
    CHECK(c->disconnect(kPhones.b.data()) == 0);
    CHECK(nextCommand() == hci::op::Disconnect);
    status(hci::op::Disconnect);
    emit(event(hci::ev::DisconnectionComplete, {0, 0x2A, 0x00, 0x16}));
    auto dc = waitPush(*c, Reply::DeviceChanged);
    CHECK(dc && !(reinterpret_cast<const DeviceInfo*>(dc->payload.data())->flags & kDevConnected));
    CHECK(c->disconnect(kPhones.b.data()) == -ENOTCONN);

    // Forget the paired one: gone from the list and the database.
    CHECK(c->forget(kPaired.b.data()) == 0);
    CHECK(c->forget(kPaired.b.data()) == -ENOENT);
    CHECK(read_file(g_db).find(kPaired.str()) == std::string::npos);
    devs = c->devices();
    CHECK(devs && devs->size() == 2);
    CHECK(read_file(g_db).find(kPhones.str()) != std::string::npos);    // the other one is kept

    // Power off: scans off, discovery refused.
    CHECK(c->setPowered(false) == 0);
    CHECK(nextCommand(&cmd) == hci::op::WriteScanEnable && cmd.size() == 5 && cmd[4] == 0);
    complete(hci::op::WriteScanEnable);
    CHECK(c->startDiscovery() == -ENETDOWN);
    CHECK(c->setPowered(true) == 0);
    CHECK(nextCommand(&cmd) == hci::op::WriteScanEnable && cmd.size() == 5 && cmd[4] == 2);
    complete(hci::op::WriteScanEnable);

    // The adapter goes away.
    ::close(g_ctrl);
    g_ctrl = -1;
    bool gone = false;
    for (int i = 0; i < 5 && !gone; ++i) {
        auto m = waitPush(*c, Reply::AdapterChanged, 1000);
        gone = m && reinterpret_cast<const AdapterInfo*>(m->payload.data())->present == 0;
    }
    CHECK(gone);
    st = c->state();
    CHECK(st && !st->present);
    CHECK(c->startDiscovery() == -ENODEV);

    c.reset();
    CHECK(stop_daemon(pid) == 0);
    CHECK(::access(g_sock.c_str(), F_OK) != 0);               // socket removed on stop

    // ── Run 2: not the compositor ───────────────────────────────────────────
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) != 0) { std::perror("socketpair"); return 2; }
    g_ctrl = sp[0];
    pid = start_daemon(daemon, "/usr/bin/true", sp[1]);
    ::close(sp[1]);
    // xblued always lets root in, so as root (a CI VM) the refused client is
    // a child that first becomes nobody; its failures come back as its exit
    // status.
    const bool as_root = ::geteuid() == 0;
    if (as_root) ::chmod(g_dir.c_str(), 0711);           // nobody may reach the socket
    const pid_t refused = as_root ? ::fork() : 0;
    if (refused < 0) { std::perror("fork"); return 2; }
    if (refused == 0) {
        if (as_root && (::setgid(65534) != 0 || ::setuid(65534) != 0)) _exit(2);
        CHECK(Client::connect(g_sock) == nullptr);
        // By hand: Hello says caps 0, anything else is refused.
        const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, g_sock.c_str(), sizeof(addr.sun_path) - 1);
        CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        Header h{kMagic, kVersion, static_cast<uint16_t>(Opcode::StartDiscovery), 7, 0, 0};
        CHECK(::send(fd, &h, sizeof(h), MSG_EOR) == static_cast<ssize_t>(sizeof(h)));
        Header r{};
        pollfd p{fd, POLLIN, 0};
        CHECK(::poll(&p, 1, 2000) == 1 && ::recv(fd, &r, sizeof(r), 0) == static_cast<ssize_t>(sizeof(r)));
        CHECK(r.kind == static_cast<uint16_t>(Reply::Error) && r.result == -EPERM && r.serial == 7);
        ::close(fd);
        if (as_root) _exit(g_failures ? 1 : 0);
    } else {
        int status = 0;
        CHECK(::waitpid(refused, &status, 0) == refused && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    // ...and the refused client never reached the controller.
    uint16_t opc;
    int inquiries = 0;
    while ((opc = nextCommand(nullptr, 300)) != 0) {
        if (opc == hci::op::Inquiry) ++inquiries;
        complete(opc);
    }
    CHECK(inquiries == 0);
    ::close(g_ctrl);
    CHECK(stop_daemon(pid) == 0);

    // ── Run 3: an allowed path that's a link, moved after the start ─────────
    // (a build's "out" link switched to a new build, whose desktop then starts).
    if (::geteuid() != 0) {
        const std::string link = g_dir + "/out-freebsdx";
        CHECK(::symlink("/usr/bin/true", link.c_str()) == 0);
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) != 0) { std::perror("socketpair"); return 2; }
        g_ctrl = sp[0];
        pid = start_daemon(daemon, link, sp[1]);
        ::close(sp[1]);
        CHECK(Client::connect(g_sock) == nullptr);              // not us yet
        ::unlink(link.c_str());
        CHECK(::symlink(me.c_str(), link.c_str()) == 0);
        auto moved = Client::connect(g_sock);
        CHECK(moved != nullptr && (moved->caps() & kCapDiscovery));
        moved.reset();
        while ((opc = nextCommand(nullptr, 300)) != 0) complete(opc);
        ::close(g_ctrl);
        CHECK(stop_daemon(pid) == 0);
        ::unlink(link.c_str());
    }

    keyboardsAndMice(daemon, me);

    ::unlink(g_db.c_str());
    ::rmdir(g_dir.c_str());
    if (g_failures) { std::fprintf(stderr, "xblued smoke: %d failure(s)\n", g_failures); return 1; }
    std::printf("xblued smoke: all checks passed\n");
    return 0;
}
