// SPDX-License-Identifier: MIT
// com.freebsdx.Modem — see xserver/modem_service.h.
#include "xserver/modem_service.h"

#include "xserver/aside.h"
#include "xserver/config_service.h"

#include <ctime>
#include "xserver/modem_info.h"
#include "xserver/modem_ops.h"
#include "xserver/priv_broker.h"
#include "xserver/xbus_reply.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);   // (xbus_dispatcher.cc; a stub elsewhere)

namespace {

namespace mi = modem;
namespace mo = modemops;

std::mutex g_mutex;                 // guards g_now
shared::ModemStatus g_now{};
std::mutex g_look_mutex;            // one look at a time (a serial port is asked in turn)
std::mutex g_wake_mutex;
std::condition_variable g_wake;
bool g_poked = false;
std::atomic<bool> g_started{false};
int g_serial_port = -1;             // the port of a u3g modem that answered AT (g_look_mutex)

constexpr auto kLookEvery = std::chrono::seconds(5);

std::atomic<uint64_t> g_test_bytes{0};   // (a made-up modem's counters: its file's bytes=)
std::atomic<bool> g_test_wifi{false};    // (and Wi-Fi with an address: wifi=1)

std::string sysctlString(const std::string& oid) {
    char buf[512];
    size_t len = sizeof(buf) - 1;
    if (::sysctlbyname(oid.c_str(), buf, &len, nullptr, 0) != 0) return {};
    buf[len] = '\0';
    return std::string(buf, ::strnlen(buf, len));
}

int sysctlInt(const std::string& oid, int fallback) {
    int v = 0;
    size_t len = sizeof(v);
    return ::sysctlbyname(oid.c_str(), &v, &len, nullptr, 0) == 0 ? v : fallback;
}

// Into a fixed field, cut on a whole UTF-8 character, ended by a 0.
void put(char* to, size_t n, std::string_view s) {
    size_t len = std::min(s.size(), n - 1);
    while (len > 0 && len < s.size() && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) --len;
    std::memcpy(to, s.data(), len);
    to[len] = '\0';
}

std::string ipv4Of(const std::string& iface) {
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return {};
    std::string out;
    for (ifaddrs* i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || iface != i->ifa_name) continue;
        if (!(i->ifa_flags & IFF_UP)) continue;
        char b[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, b, sizeof(b));
        out = b;
        break;
    }
    ::freeifaddrs(all);
    return out;
}

shared::ModemStatus wire(const mi::Status& s, const std::string& iface, const std::string& model,
                         const std::string& address, bool can_connect) {
    shared::ModemStatus w{};
    w.present_ = 1;
    w.kind_ = static_cast<uint8_t>(s.kind);
    w.sim_ = static_cast<uint8_t>(s.sim);
    w.reg_ = static_cast<uint8_t>(s.reg);
    w.tech_ = static_cast<uint8_t>(s.tech);
    w.bars_ = static_cast<int8_t>(mi::bars(s.dbm));
    w.pin_tries_ = static_cast<int8_t>(s.pin_tries >= 0 && s.pin_tries < 100 ? s.pin_tries : -1);
    w.connected_ = s.connected ? 1 : 0;
    w.roaming_allowed_ = s.roaming_allowed ? 1 : 0;
    w.can_connect_ = can_connect ? 1 : 0;
    w.dbm_ = s.dbm;
    put(w.interface_, sizeof(w.interface_), iface);
    put(w.provider_, sizeof(w.provider_), s.provider);
    put(w.address_, sizeof(w.address_), address);
    put(w.model_, sizeof(w.model_), model);
    return w;
}

// ── A made-up modem (FBX_TEST_MODEM) ──
std::optional<shared::ModemStatus> fromTestFile(const char* path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    mi::Status s;
    std::string iface = "umb0", model = "Test modem", address;
    g_test_wifi = false;                    // (only while the file says so)
    for (std::string line; std::getline(in, line);) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        const int n = std::atoi(v.c_str());
        if (k == "kind") s.kind = v == "card" ? mi::Kind::NetworkCard : v == "serial" ? mi::Kind::Serial : mi::Kind::Mbim;
        else if (k == "iface") iface = v;
        else if (k == "sim") s.sim = static_cast<mi::Sim>(n);
        else if (k == "reg") s.reg = static_cast<mi::Reg>(n);
        else if (k == "tech") s.tech = static_cast<mi::Tech>(n);
        else if (k == "dbm") s.dbm = n;
        else if (k == "provider") s.provider = v;
        else if (k == "model") model = v;
        else if (k == "connected") s.connected = n != 0;
        else if (k == "address") address = v;
        else if (k == "pin_tries") s.pin_tries = n;
        else if (k == "roaming") s.roaming_allowed = n != 0;
        else if (k == "bytes") g_test_bytes = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "wifi") g_test_wifi = n != 0;
    }
    return wire(s, iface, model, s.connected ? address : "", s.kind != mi::Kind::Serial);
}

// ── MBIM: umbN ──
std::optional<shared::ModemStatus> lookMbim(const std::string& iface) {
    mi::UmbInfo info{};
    ifreq ifr{};
    std::strncpy(ifr.ifr_name, iface.c_str(), sizeof(ifr.ifr_name) - 1);
    ifr.ifr_data = reinterpret_cast<caddr_t>(&info);
    const int sock = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) return std::nullopt;
    const bool ok = ::ioctl(sock, SIOCGUMBINFO, &ifr) == 0;
    ::close(sock);
    mi::forget(info);                                   // (the APN's password: not ours to hold)
    if (!ok) return std::nullopt;
    mi::Status s = mi::fromUmb(info);
    const std::string address = ipv4Of(iface);
    s.connected = s.connected && !address.empty();
    std::string model = mi::utf8(info.hwinfo, sizeof(info.hwinfo) / 2);
    if (model.empty()) model = mi::utf8(info.fwinfo, sizeof(info.fwinfo) / 2);
    return wire(s, iface, model, s.connected ? address : "", true);
}

// ── A network card that is a modem: ueN ──
std::optional<shared::ModemStatus> lookNetworkCard(const std::string& iface) {
    const std::string parent = sysctlString("net.ue." + iface.substr(2) + ".%parent");   // "cdce0"
    size_t d = parent.size();
    while (d > 0 && parent[d - 1] >= '0' && parent[d - 1] <= '9') --d;
    if (d == 0 || d == parent.size()) return std::nullopt;
    const std::string driver = parent.substr(0, d), unit = parent.substr(d);
    const std::string node = "dev." + driver + "." + unit + ".";
    if (!mi::networkCardIsModem(driver, sysctlString(node + "%pnpinfo"))) return std::nullopt;
    mi::Status s;
    s.kind = mi::Kind::NetworkCard;
    const std::string address = ipv4Of(iface);
    s.connected = !address.empty();
    std::string model = sysctlString(node + "%desc");
    if (const size_t comma = model.find(','); comma != std::string::npos) model.resize(comma);   // ("…, class 2/0, rev …")
    if (model.empty()) model = driver == "ipheth" ? "iPhone" : "Mobile broadband";
    return wire(s, iface, model, address, true);
}

// ── AT on a serial port: u3g ──
// One command, its whole reply, or "" after `ms` without an OK or an ERROR.
std::string ask(int fd, const char* cmd, int ms = 1500) {
    ::tcflush(fd, TCIOFLUSH);
    const size_t len = std::strlen(cmd);
    if (::write(fd, cmd, len) != static_cast<ssize_t>(len)) return {};
    std::string got;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    char buf[256];
    while (std::chrono::steady_clock::now() < end && got.size() < 4096) {
        const int left = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count());
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, std::max(left, 1)) <= 0) continue;
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        got.append(buf, static_cast<size_t>(n));
        if (mi::at::ended(got)) return got;
    }
    return {};
}

int openPort(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return -1;
    termios t{};
    if (::tcgetattr(fd, &t) == 0) {
        ::cfmakeraw(&t);
        t.c_cflag |= CLOCAL | CREAD;
        (void)::tcsetattr(fd, TCSANOW, &t);
    }
    return fd;
}

std::optional<shared::ModemStatus> lookSerial() {
    for (int n = 0; n < 8; ++n) {
        const std::string node = "dev.u3g." + std::to_string(n) + ".";
        const std::string tty = sysctlString(node + "ttyname");                 // "U0"
        if (tty.empty()) continue;
        const int ports = std::clamp(sysctlInt(node + "ttyports", 1), 1, 8);
        mi::Status s;
        s.kind = mi::Kind::Serial;
        std::string model = sysctlString(node + "%desc");
        if (const size_t comma = model.find(','); comma != std::string::npos) model.resize(comma);
        std::string port = "cua" + tty + ".0";
        // The port that answers AT: the one before, else each in turn. Unreadable to the desktop
        // (uucp:dialer 0660 by default): shown, with nothing known.
        for (int i = 0; i < ports; ++i) {
            const int p = g_serial_port >= 0 && g_serial_port < ports ? (i == 0 ? g_serial_port : (i == g_serial_port ? 0 : i)) : i;
            const std::string path = "/dev/cua" + tty + "." + std::to_string(p);
            if (::access(path.c_str(), R_OK | W_OK) != 0) continue;
            const int fd = openPort(path);
            if (fd < 0) continue;
            if (mi::at::ok(ask(fd, "AT\r", 800))) {
                g_serial_port = p;
                port = "cua" + tty + "." + std::to_string(p);
                s.sim = mi::at::sim(ask(fd, "AT+CPIN?\r"));
                s.dbm = mi::at::dbm(ask(fd, "AT+CSQ\r"));
                s.reg = mi::at::reg(ask(fd, "AT+CREG?\r"));
                if (s.reg != mi::Reg::Home && s.reg != mi::Reg::Roaming)
                    if (const mi::Reg lte = mi::at::reg(ask(fd, "AT+CEREG?\r"), "+CEREG:"); lte != mi::Reg::Unknown && lte != mi::Reg::Off) s.reg = lte;
                (void)ask(fd, "AT+COPS=3,0\r");                             // (the name in letters)
                mi::at::operatorOf(ask(fd, "AT+COPS?\r", 3000), s);
                ::close(fd);
                break;
            }
            ::close(fd);
        }
        return wire(s, port, model.empty() ? "Mobile modem" : model, "", false);
    }
    return std::nullopt;
}

// The modem there is, of the three kinds (MBIM first, then a network card, then AT).
shared::ModemStatus look() {
    std::lock_guard<std::mutex> lk(g_look_mutex);
    if (const char* f = std::getenv("FBX_TEST_MODEM"); f && *f) {
        if (auto t = fromTestFile(f)) return *t;
        return {};
    }
    std::optional<shared::ModemStatus> card;
    if (struct if_nameindex* names = ::if_nameindex()) {
        std::optional<shared::ModemStatus> mbim;
        for (struct if_nameindex* i = names; i->if_index != 0 && !mbim; ++i) {
            const std::string n = i->if_name;
            if (mo::interfaceOk(n) && mo::isMbim(n)) mbim = lookMbim(n);
            else if (mo::interfaceOk(n) && !card) card = lookNetworkCard(n);
        }
        ::if_freenameindex(names);
        if (mbim) return *mbim;
    }
    if (card) return *card;
    if (auto serial = lookSerial()) return *serial;
    return {};
}

bool same(const shared::ModemStatus& a, const shared::ModemStatus& b) {
    shared::ModemStatus x = a, y = b;
    x.result_ = y.result_ = 0;
    return std::memcmp(&x, &y, sizeof(x)) == 0;
}

void broadcast(const shared::ModemStatus& st) {
    shared::XBusMessage b{};
    std::strncpy(b.service_name_, "com.freebsdx.Modem", sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(shared::ModemOpcode::ModemChanged);
    std::memcpy(b.payload_, &st, sizeof(st));
    BroadcastXBusMessage(b);
}

// A SIM that has just asked for its PIN (or its PUK): said once, until it's unlocked or the
// modem goes. Clicked in the list, it opens Settings' Mobile Network, where the PIN is typed.
void sayIfLocked(const shared::ModemStatus& was, const shared::ModemStatus& now) {
    constexpr uint8_t kPin = static_cast<uint8_t>(modem::Sim::PinNeeded), kPuk = static_cast<uint8_t>(modem::Sim::PukNeeded);
    if (!now.present_ || (now.sim_ != kPin && now.sim_ != kPuk)) return;
    if (was.present_ && was.sim_ == now.sim_) return;
    const bool here = now.sim_ == kPin && now.kind_ == static_cast<uint8_t>(modem::Kind::Mbim);
    svc::tell({"Mobile network",
               now.sim_ == kPuk ? "The SIM card is blocked" : "The SIM card is locked",
               here ? "Type its PIN in Settings to use mobile data."
                    : now.sim_ == kPuk ? "Unblock it with its PUK in a phone, then plug the modem in again."
                                       : "Unlock it in a phone, or turn its PIN off there, then plug the modem in again.",
               15000, true, "com.freebsdx.settings", "mobile"});
}

// ── The data used ──
// The interface's own counters (in and out, since it came), read by anyone. This month's total
// is kept in the settings as "modem.used" = "2026-12 123456789": written at most once a minute,
// and as the connection ends, not at every look.
uint64_t bytesOf(const std::string& iface) {
    if (const char* f = std::getenv("FBX_TEST_MODEM"); f && *f) return g_test_bytes;
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return 0;
    uint64_t n = 0;
    for (ifaddrs* i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK || !i->ifa_data || iface != i->ifa_name) continue;
        const auto* d = static_cast<const if_data*>(i->ifa_data);
        n = d->ifi_ibytes + d->ifi_obytes;
        break;
    }
    ::freeifaddrs(all);
    return n;
}

std::string thisMonth() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    ::localtime_r(&t, &local);
    char b[16];
    std::strftime(b, sizeof(b), "%Y-%m", &local);
    return b;
}

constexpr uint64_t kMB = 1000000;
uint64_t wholeMB(uint64_t b) { return b / kMB * kMB; }

struct Used {
    bool loaded = false, was_on = false;
    std::string month, iface;
    uint64_t total = 0, saved = 0;          // this month's
    uint64_t last = 0, at_connect = 0;      // the counters, at the last look and as it connected
    std::chrono::steady_clock::time_point saved_at{};
};
std::mutex g_used_mutex;
Used g_used;

void count(shared::ModemStatus& st) {
    std::lock_guard<std::mutex> lk(g_used_mutex);
    Used& u = g_used;
    if (!u.loaded) {
        u.loaded = true;
        const std::string kept = ConfigService::get("modem.used", "");
        if (const size_t sp = kept.find(' '); sp != std::string::npos) {
            u.month = kept.substr(0, sp);
            u.total = u.saved = std::strtoull(kept.c_str() + sp + 1, nullptr, 10);
        }
    }
    if (const std::string m = thisMonth(); m != u.month) {     // (a new month: from nothing)
        const bool had = u.total > 0;
        u.month = m;
        u.total = 0;
        u.saved = had ? static_cast<uint64_t>(-1) : 0;          // (the old month's, replaced at the next chance)
    }
    const bool on = st.present_ && st.connected_;
    const std::string iface(st.interface_, ::strnlen(st.interface_, sizeof(st.interface_)));
    if (on) {
        const uint64_t now = bytesOf(iface);
        if (!u.was_on || iface != u.iface) { u.at_connect = u.last = now; u.iface = iface; }
        if (now < u.last) u.at_connect = u.last = 0;            // (its counters began again)
        u.total += now - u.last;
        u.last = now;
        st.used_now_ = wholeMB(now - u.at_connect);
    }
    const bool ended = u.was_on && !on;
    u.was_on = on;
    st.used_month_ = wholeMB(u.total);
    const auto t = std::chrono::steady_clock::now();
    const bool due = u.saved == static_cast<uint64_t>(-1) ||
                     (u.total >= u.saved + kMB && t - u.saved_at >= std::chrono::minutes(1));
    if (u.total != u.saved && (ended || due)) {
        ConfigService::set("modem.used", u.month + " " + std::to_string(u.total));
        u.saved = u.total;
        u.saved_at = t;
    }
}

// Looked at again: kept, and told to everyone if it changed. The new state.
shared::ModemStatus refresh() {
    shared::ModemStatus now = look();
    count(now);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        changed = !same(now, g_now);
        if (changed) {
            sayIfLocked(g_now, now);
            if (now.present_ && !g_now.present_) std::cerr << "[Modem] " << now.model_ << " (" << now.interface_ << ")\n";
            else if (!now.present_ && g_now.present_) std::cerr << "[Modem] " << g_now.interface_ << " gone\n";
            else if (now.connected_ != g_now.connected_) std::cerr << "[Modem] " << now.interface_ << (now.connected_ ? " online" : " offline") << "\n";
            g_now = now;
        }
    }
    if (changed) broadcast(now);
    return now;
}

// Wi-Fi with an IPv4 address (anyone may look).
bool wifiHasAddress() {
    if (const char* f = std::getenv("FBX_TEST_MODEM"); f && *f) return g_test_wifi;
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return false;
    bool found = false;
    for (ifaddrs* i = all; i && !found; i = i->ifa_next)
        found = i->ifa_addr && i->ifa_addr->sa_family == AF_INET && std::strncmp(i->ifa_name, "wlan", 4) == 0;
    ::freeifaddrs(all);
    return found;
}

// While the modem is online, Wi-Fi is the way out whenever it has an address (modem.route sets
// it): asked as the modem comes online and each time Wi-Fi comes or goes. (The watch's alone.)
void keepTheWayOut(const shared::ModemStatus& st) {
    static bool was_on = false, had_wifi = false;
    const bool on = st.present_ && st.connected_;
    const bool wifi = on && wifiHasAddress();
    if (on && (!was_on || wifi != had_wifi)) {
        const std::string iface(st.interface_, ::strnlen(st.interface_, sizeof(st.interface_)));
        if (const int32_t rc = runPrivilegedOp(mo::kModemRoute, iface); rc != 0)
            std::cerr << "[Modem] the way out wasn't looked at (" << rc << ")\n";
    }
    was_on = on;
    had_wifi = wifi;
}

void watch() {
    for (;;) {
        try { keepTheWayOut(refresh()); } catch (...) {}
        std::unique_lock<std::mutex> lk(g_wake_mutex);
        g_wake.wait_for(lk, kLookEvery, [] { return g_poked; });
        g_poked = false;
    }
}

void reply(const std::shared_ptr<IpcSocket>& client, shared::XBusMessage response, shared::ModemStatus st, int32_t result) {
    if (!client) return;
    st.result_ = result;
    std::memset(response.payload_, 0, sizeof(response.payload_));
    std::memcpy(response.payload_, &st, sizeof(st));
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
}

// What the SIM says to a PIN that was passed on, waited for (some seconds at most): 0, -EACCES
// for a wrong one, -EIO with no answer. Without it a wrong PIN looked as if nothing had happened,
// and typed again and again it blocks the card.
int32_t pinAnswer(int tries) {
    for (int i = 0; i < 24; ++i) {
        const shared::ModemStatus now = refresh();
        if (!now.present_) return -EIO;
        switch (mi::pinSaid(tries, static_cast<mi::Sim>(now.sim_), now.pin_tries_)) {
        case mi::PinSaid::Right:   return 0;
        case mi::PinSaid::Wrong:   return -EACCES;
        case mi::PinSaid::Failed:  return -EIO;
        case mi::PinSaid::Nothing: break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return -EIO;
}

// A root request on a worker, then the modem looked at again and that answered. (`tries`: those
// left before a PIN that's given.)
void asRoot(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& response, const char* verb, std::string arg, std::optional<int> tries = {}) {
    auto work = [client, response, verb, tries](std::string a) {
        int32_t rc = runPrivilegedOp(verb, a);
        ::explicit_bzero(a.data(), a.size());
        if (rc == 0 && tries) rc = pinAnswer(*tries);
        reply(client, response, refresh(), rc < 0 ? rc : rc == 0 ? 0 : -EIO);
    };
    try {
        aside([work, a = arg]() mutable { work(std::move(a)); });
    } catch (...) {
        work(arg);
    }
    ::explicit_bzero(arg.data(), arg.size());
}

}  // namespace

void ModemService::init() noexcept {
    if (g_started.exchange(true)) return;
    try {
        std::thread(watch).detach();
    } catch (...) {
        g_started = false;
    }
}

shared::ModemStatus ModemService::status() noexcept {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_now;
}

void ModemService::lookNow() noexcept {
    {
        std::lock_guard<std::mutex> lk(g_wake_mutex);
        g_poked = true;
    }
    g_wake.notify_one();
}

void ModemService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    const XBusMessage response = msg;
    const ModemStatus now = status();
    switch (static_cast<ModemOpcode>(msg.opcode_)) {
    case ModemOpcode::GetStatus:
        reply(client, response, now, 0);
        break;
    case ModemOpcode::EnterPin: {
        ModemPinRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.interface_[sizeof(req.interface_) - 1] = req.pin_[sizeof(req.pin_) - 1] = '\0';
        std::string arg = std::string(req.interface_) + "\n" + req.pin_;
        ::explicit_bzero(&req, sizeof(req));
        if (!mo::readPin(arg)) reply(client, response, now, -EINVAL);
        else asRoot(client, response, mo::kModemPin, arg, now.pin_tries_);
        ::explicit_bzero(arg.data(), arg.size());
        break;
    }
    case ModemOpcode::Connect: {
        ModemConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.interface_[sizeof(req.interface_) - 1] = req.apn_[sizeof(req.apn_) - 1] = '\0';
        req.username_[sizeof(req.username_) - 1] = req.password_[sizeof(req.password_) - 1] = '\0';
        std::string arg = std::string(req.interface_) + "\n" + req.apn_ + "\n" + req.username_ + "\n" + req.password_ + "\n" +
                          (req.roaming_ ? "1" : "0");
        ::explicit_bzero(&req, sizeof(req));
        if (now.present_ && !now.can_connect_) reply(client, response, now, -ENOTSUP);   // (AT: no PPP)
        else if (!mo::readConnect(arg)) reply(client, response, now, -EINVAL);
        else asRoot(client, response, mo::kModemConnect, arg);
        ::explicit_bzero(arg.data(), arg.size());
        break;
    }
    case ModemOpcode::Disconnect: {
        ModemConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.interface_[sizeof(req.interface_) - 1] = '\0';
        const std::string iface = req.interface_;
        ::explicit_bzero(&req, sizeof(req));
        if (!mo::disconnectOk(iface)) reply(client, response, now, -EINVAL);
        else asRoot(client, response, mo::kModemDisconnect, iface);
        break;
    }
    default:
        break;
    }
}

}  // namespace fbx::xserver
