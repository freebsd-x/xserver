#include "xserver/net_iface.h"
#include "xserver/aside.h"
#include "xserver/wifi_commands.h"
#include "xserver/wpa_ctrl.h"
#include "xserver/network_service.h"
#include "xserver/wifi_scan.h"
#include "xserver/wifi_signal.h"
#include "xserver/wifi_saved.h"
#include "xserver/headless_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/xsessiond_protocol.h"
#include "xserver/xbus_reply.h"
#include "xserver/config_service.h"
#include "xserver/async_shell.h"
#include "xserver/ipc_socket.h"
#include "xserver/shell_util.h"
#include "shared/logger.h"
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <iostream>
#include <vector>
#include <cstdio>
#include <algorithm>
#include <sstream>
#include <string_view>
#include <regex>
#include <thread>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

// ── Cached scan results (populated by scanBackground()) ──────────────────────
std::vector<shared::WifiNetwork> NetworkService::scan_cache_;
std::mutex NetworkService::scan_mutex_;
std::atomic<bool> NetworkService::scanning_{false};

// ── Interface helpers ─────────────────────────────────────────────────────────

// The one the computer is online with (net_iface.h), but not `but`.
static std::string findActiveInterface(const std::string& but) noexcept try {
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return {};
    std::vector<netiface::Iface> found;
    for (const ifaddrs* a = all; a; a = a->ifa_next) {
        auto it = std::ranges::find(found, std::string_view(a->ifa_name), &netiface::Iface::name);
        if (it == found.end()) it = found.insert(found.end(), {.name = a->ifa_name});
        it->up = (a->ifa_flags & IFF_UP) != 0;
        it->special = (a->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0;
        if (!a->ifa_addr) continue;
        if (a->ifa_addr->sa_family == AF_INET) it->address = true;
        if (a->ifa_addr->sa_family == AF_LINK && a->ifa_data)
            it->link = static_cast<const if_data*>(a->ifa_data)->ifi_link_state != LINK_STATE_DOWN;
    }
    ::freeifaddrs(all);
    return netiface::online(found, but);
} catch (...) { return {}; }

static std::string findWlanInterface() noexcept {
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    for (int i = 0; i < 4; ++i) {
        std::string name = "wlan" + std::to_string(i);
        struct ifreq ifr{};
        std::strncpy(ifr.ifr_name, name.c_str(), IFNAMSIZ - 1);
        if (::ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
            ::close(fd);
            return name;
        }
    }
    ::close(fd);
    return {};
}

// A headless test's fake wpa_supplicant (FBX_TEST_WPA): set the first time a
// Network call comes; then the status is the fake's too (and not this computer's).
static bool g_test_wpa = false;
static std::atomic<bool> g_test_down{false};   // (and whether its adapter is off)

// ── The adapter itself ────────────────────────────────────────────────────────

// Left the network since the adapter was last started. Leaving one can jam the driver's
// send queue (iwm: "No buffer space available" on everything sent after joining again),
// and only stopping the adapter empties it: so it's started afresh before the next join.
static std::atomic<bool> g_left{false};
// One at a time: off and on again tapped quickly end as the last tap said.
static std::mutex g_power_mutex;

static bool wlanIsUp(const std::string& wlan) noexcept {
    if (g_test_wpa) return !g_test_down;
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return true;
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, wlan.c_str(), IFNAMSIZ - 1);
    const bool up = ::ioctl(fd, SIOCGIFFLAGS, &ifr) != 0 || (ifr.ifr_flags & IFF_UP) != 0;
    ::close(fd);
    return up;
}

// xsessiond's to do (root). A headless run asks only a test's fake one, never this computer's.
static bool setWlanUp(const std::string& wlan, bool up) noexcept {
    if (HeadlessService::isHeadless() && !(g_test_wpa && std::getenv(xsessiond::kSocketPathEnv))) return false;
    const int rc = runPrivilegedOp(privops::kWlanState, wlan + (up ? ":1" : ":0"));
    if (rc != 0)
        LOG_WARN("Wi-Fi: can't turn {} {} ({})", wlan, up ? "on" : "off",
                 rc == kBrokerUnreachable ? "no root helper" : "refused");
    else if (g_test_wpa)
        g_test_down = !up;
    return rc == 0;
}

// Before joining: the adapter on, and started afresh if a network was left since.
static void startAdapter(const std::string& wlan) noexcept {
    const bool left = g_left.exchange(false);
    if (left && wlanIsUp(wlan)) (void)setWlanUp(wlan, false);
    if (!left && wlanIsUp(wlan)) return;
    if (!setWlanUp(wlan, true)) return;
    // wpa_supplicant hears of it a moment later, and refuses to join until then.
    for (int i = 0; i < 25; ++i) {
        const std::string st = wpa::request(wlan, "STATUS");
        if (!st.empty() && st.find("wpa_state=INTERFACE_DISABLED") == std::string::npos) break;
        ::usleep(200 * 1000);
    }
}

static std::string runCmd(std::vector<std::string> args) noexcept {
    // Never block the compositor's event loop: wpa_cli/ifconfig can hang when
    // wpa_supplicant isn't responding. Return the cached output and refresh it
    // on a background thread (see AsyncShellCache).
    return g_asyncShell.get(std::move(args), 4, std::chrono::seconds(5));
}

// Asked to join network `id`: true once it's connected; false when it was refused, or hasn't
// been in 20 seconds (a scan and an answer from far away take longer than a moment).
static bool waitJoined(const std::string& wlan, const std::string& id) {
    for (int i = 0; i < 80; ++i) {
        if (wifi::joined(wpa::request(wlan, "STATUS"), id)) return true;
        // (Not at first: a saved one may still be marked from an earlier try.)
        const auto all = i < 16 ? std::vector<wifi::KnownNet>{} : wifi::parseListNetworks(wpa::request(wlan, "LIST_NETWORKS"));
        if (std::ranges::any_of(all, [&](const wifi::KnownNet& k) { return k.id == id && k.refused; })) return false;
        ::usleep(250 * 1000);
    }
    return false;
}

static bool isJoined(const std::string& wlan) noexcept {
    return wpa::request(wlan, "STATUS").find("wpa_state=COMPLETED") != std::string::npos;
}

// Is `ssid` heard now? What was heard last, else a fresh look (up to 4 seconds).
static bool heardNow(const std::string& wlan, const std::string& ssid) {
    const auto has = [&] {
        return std::ranges::any_of(wifi::scanResults(wpa::request(wlan, "SCAN_RESULTS")), [&](const shared::WifiNetwork& w) {
            return ssid == std::string(w.ssid_, strnlen(w.ssid_, sizeof(w.ssid_)));
        });
    };
    if (has()) return true;
    (void)wpa::request(wlan, "SCAN");
    for (int i = 0; i < 8; ++i) {
        ::usleep(500 * 1000);
        if (has()) return true;
    }
    return false;
}

// An adapter that hears nothing, and is on no network: off and on again. At most once in 30
// seconds, as there may be no network here at all. False where it wasn't done.
static bool restartDeaf(const std::string& wlan) noexcept {
    std::lock_guard<std::mutex> lk(g_power_mutex);
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (last.time_since_epoch().count() != 0 && now - last < std::chrono::seconds(30)) return false;
    if (!wlanIsUp(wlan) || isJoined(wlan)) return false;
    last = now;
    LOG_WARN("Wi-Fi: {} hears nothing; starting it again", wlan);
    g_left = true;                          // (so it's stopped first)
    startAdapter(wlan);
    (void)wpa::request(wlan, "RECONNECT");   // back to a saved network, if one is near
    return wlanIsUp(wlan);
}

// ── GetStatus ─────────────────────────────────────────────────────────────────

shared::NetworkStatus NetworkService::getStatus(bool fresh) noexcept {
    shared::NetworkStatus status{};
    std::strcpy(status.ip_address_, "0.0.0.0");

    // Try wpa_cli first for SSID + signal
    std::string wlan = findWlanInterface();
    status.wifi_ = wlan.empty() ? 0u : 1u;
    bool off_net = false;   // Wi-Fi is off, or on no network: an address left on it says nothing
    if (!wlan.empty() && !wlanIsUp(wlan)) {
        off_net = true;
    } else if (!wlan.empty()) {
        std::string wpa_out = g_test_wpa || fresh ? wpa::request(wlan, "STATUS") : runCmd({"wpa_cli", "-i", wlan, "status"});
        std::istringstream ss(wpa_out);
        std::string line;
        while (std::getline(ss, line)) {
            if (line.rfind("ssid=", 0) == 0)
                std::strncpy(status.current_ssid_, wifi::unescape(line.substr(5)).c_str(),
                             sizeof(status.current_ssid_) - 1);
            if (line.rfind("wpa_state=COMPLETED", 0) == 0)
                status.is_connected_ = 1;
        }
        off_net = !status.is_connected_ && wpa_out.find("wpa_state=") != std::string::npos;
        if (off_net) std::memset(status.current_ssid_, 0, sizeof(status.current_ssid_));   // (one it's only trying)
        if (status.is_connected_)
            status.signal_strength_ = wifi::signalDbm(runCmd({"ifconfig", wlan, "list", "sta"}));
    }

    // IP address from ioctl
    std::string iface = g_test_wpa ? std::string{} : findActiveInterface(off_net ? wlan : std::string{});
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && !iface.empty()) {
        struct ifreq ifr{};
        std::strncpy(ifr.ifr_name, iface.c_str(), IFNAMSIZ - 1);
        if (::ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            auto* addr = reinterpret_cast<struct sockaddr_in*>(&ifr.ifr_addr);
            std::strncpy(status.ip_address_, inet_ntoa(addr->sin_addr),
                         sizeof(status.ip_address_) - 1);
            status.is_connected_ = 1;
        }
        ::close(fd);
    }

    // (Not for a cable: it was shown as the last Wi-Fi network.)
    if (status.is_connected_ && status.current_ssid_[0] == '\0' && (iface.empty() || netiface::isWifi(iface)))
        std::strncpy(status.current_ssid_,
                     ConfigService::get("net.last_ssid", "").c_str(),
                     sizeof(status.current_ssid_) - 1);

    // Bytes received and sent so far: the interface's own counters.
    if (ifaddrs* all = nullptr; !iface.empty() && ::getifaddrs(&all) == 0) {
        for (const ifaddrs* a = all; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_LINK || !a->ifa_data || iface != a->ifa_name) continue;
            const auto* d = static_cast<const if_data*>(a->ifa_data);
            status.rx_bytes_ = d->ifi_ibytes;
            status.tx_bytes_ = d->ifi_obytes;
            break;
        }
        ::freeifaddrs(all);
    }

    return status;
}

// Tell the shell and Settings, with the status: they read it, and an empty one says "not connected".
static void tellChanged() noexcept {
    shared::XBusMessage bcast{};
    bcast.magic_ = shared::XBUS_MAGIC;
    std::strncpy(bcast.service_name_, "com.freebsdx.Network", sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::NetworkOpcode::NetworkChanged);
    shared::NetworkStatus st = NetworkService::getStatus(true);
    std::memcpy(bcast.payload_, &st, sizeof(st));
    BroadcastXBusMessage(bcast);
}

// ── Scan (background + cache) ──────────────────────────────────────────────────

void NetworkService::scanBackground() noexcept {
    std::vector<shared::WifiNetwork> networks;
    std::string wlan = findWlanInterface();
    if (wlan.empty()) { std::lock_guard<std::mutex> lk(scan_mutex_); scan_cache_ = networks; return; }

    if (!g_test_wpa && !wlanIsUp(wlan)) {   // Wi-Fi is off: nothing to be heard
        { std::lock_guard<std::mutex> lk(scan_mutex_); scan_cache_.clear(); }
        tellChanged();
        return;
    }
    LOG_INFO("Wi-Fi scan on {}", wlan);

    // Trigger a fresh scan (returns immediately) over the control socket —
    // this runs on a background thread, so a blocking request is fine.
    const auto scan = [&](unsigned secs) {
        (void)wpa::request(wlan, "SCAN");
        // Give the driver some time to collect results
        ::sleep(secs);
        // Read results (SCAN_RESULTS, the format wpa_cli prints):
        //   bssid / frequency / signal level / flags / ssid
        std::string out = wpa::request(wlan, "SCAN_RESULTS");
        if (out.find("bssid") == std::string::npos) {
            // Fallback: ifconfig wlan scan
            out = spawnArgvCapture({"ifconfig", wlan, "scan"}, {.timeout_sec = 10});
            networks = wifi::ifconfigScan(out);
        } else {
            networks = wifi::scanResults(out);
        }
    };
    scan(2);
    // Nothing at all: the card may not have started (iwm: "iwm_init_hw failed", and then
    // "could not initiate scan" for ever). Off and on, its driver starts it again.
    if (networks.empty() && restartDeaf(wlan)) scan(5);

    size_t n;
    { std::lock_guard<std::mutex> lk(scan_mutex_); scan_cache_ = std::move(networks); n = scan_cache_.size(); }
    LOG_INFO("Scan complete: {} networks", n);

    tellChanged();   // so Settings refreshes its list
}

// ── Connect ───────────────────────────────────────────────────────────────────

void NetworkService::connect(const shared::WifiConnectRequest& req) noexcept {
    std::string wlan = findWlanInterface();
    if (wlan.empty()) {
        std::cerr << "[NetworkService] No wlan interface\n";
        svc::tellUser("Wi-Fi", "Couldn't join", "This computer has no Wi-Fi adapter that works.");
        return;
    }

    std::string ssid(req.ssid_, strnlen(req.ssid_, sizeof(req.ssid_)));
    std::string pass(req.passphrase_, strnlen(req.passphrase_, sizeof(req.passphrase_)));

    std::cout << "[NetworkService] Connecting to \"" << ssid << "\"\n";
    { std::lock_guard<std::mutex> lk(g_power_mutex); startAdapter(wlan); }

    // On a network, and the one chosen isn't heard: it stays on the one it's on. Joining left
    // that first, looked 20 seconds for one that wasn't there and went back, offline all that
    // time (an iwm card that had stopped hearing 2.4 GHz, 2026-12-31). The list may be old, so
    // a fresh look first. (Hidden networks aren't joined here: one not heard can't be.)
    if (isJoined(wlan) && !heardNow(wlan, ssid)) {
        std::cout << "[NetworkService] \"" << ssid << "\" isn't heard; staying on the network it's on\n";
        svc::tellUser("Wi-Fi", {"{0} isn't heard here", ssid},
                      "You're still on the network you were on. Move closer, or turn Wi-Fi off and on, then try again.");
        tellChanged();
        return;
    }

    // Over wpa_supplicant's control socket (wpa_ctrl.h): no wpa_cli, no
    // shell, no secret on a command line. ADD_NETWORK creates the network and
    // returns its id; joinCommands sets the SSID (hex) and the PSK derived from
    // the passphrase, then enables and selects it.
    // Selecting one network switches every other one off until the next start.
    // Those that were to be joined on their own are put back afterwards.
    std::vector<std::string> others, same;
    bool known = false, by_hand = false;   // joined with what is saved; only when asked to
    std::string id;
    for (const auto& k : wifi::parseListNetworks(wpa::request(wlan, "LIST_NETWORKS"))) {
        if (k.ssid == ssid) { same.push_back(k.id); by_hand = by_hand || k.disabled; }
        if (k.ssid == ssid && pass.empty() && !known) { known = true; id = k.id; if (k.disabled) continue; }
        if (!k.disabled) others.push_back(k.id);
    }
    if (!known) id = wpa::request(wlan, "ADD_NETWORK");
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
    if (!wifi::validNetworkId(id)) {
        std::cerr << "[NetworkService] wpa_supplicant didn't add a network (" << id << ")\n";
        svc::tellUser("Wi-Fi", {"Couldn't join {0}", ssid}, "The Wi-Fi service didn't answer. Turn Wi-Fi off and on, then try again.");
        tellChanged();
        return;
    }
    auto cmds = wifi::joinCommands(id, ssid, pass);
    if (known) cmds.assign(1, "SELECT_NETWORK " + id);
    if (cmds.empty()) {
        std::cerr << "[NetworkService] Not a valid WPA passphrase (8-63 printable characters)\n";
        (void)wpa::request(wlan, "REMOVE_NETWORK " + id);
        svc::tellUser("Wi-Fi", "That password can't be right", "A Wi-Fi password has 8 to 63 characters.");
        tellChanged();
        return;
    }
    for (const auto& c : cmds) {
        if (wpa::request(wlan, c).rfind("OK", 0) != 0) {
            std::cerr << "[NetworkService] wpa_supplicant refused " << c.substr(0, c.find(' ', 12)) << "\n";
            if (!known) (void)wpa::request(wlan, "REMOVE_NETWORK " + id);
            svc::tellUser("Wi-Fi", {"Couldn't join {0}", ssid}, "The Wi-Fi service refused it. Turn Wi-Fi off and on, then try again.");
            tellChanged();
            return;
        }
    }

    const bool joined = waitJoined(wlan, id);
    if (joined && !HeadlessService::isHeadless()) (void)spawnArgvRun({"dhclient", wlan}, 30);   // its address
    // One that couldn't be joined isn't kept: it was in the list of saved networks, and
    // joining it again without typing the password used the wrong one.
    if (!joined && !known) (void)wpa::request(wlan, "REMOVE_NETWORK " + id);
    for (const auto& o : others) (void)wpa::request(wlan, "SET_NETWORK " + o + " disabled 0");
    if (!joined && !known && !others.empty()) (void)wpa::request(wlan, "REASSOCIATE");   // back to one of those

    if (by_hand && (joined || known)) (void)wpa::request(wlan, "SET_NETWORK " + id + " disabled 1");   // (it stays connected)

    // Joined: kept in the system's own list, so it's joined again after a restart.
    // Not before, or a mistyped password would be kept too.
    if (!joined) {
        svc::tellUser("Wi-Fi", {"Couldn't join {0}", ssid},
                      pass.empty() ? "It may be out of reach, or need a password." : "Check the password, or move closer.");
    } else if (!known && !HeadlessService::isHeadless()) {
        const int rc = runPrivilegedOp(privops::kWifiSave,
                                       wifi::ssidHex(ssid) + ":" + (pass.empty() ? std::string() : wifi::pskHex(pass, ssid)));
        if (rc == 0) {
            for (const auto& o : same) (void)wpa::request(wlan, "REMOVE_NETWORK " + o);   // what it was before
        } else {
            svc::tellUser("Wi-Fi", {"{0} wasn't saved", ssid},
                          rc == -EEXIST ? "One with this name is saved already, with another kind of login."
                          : rc == -EINVAL ? "Restart the computer first, to finish the last update."
                          : rc == kBrokerUnreachable ? kNoRootHelper
                          : "It's connected, but will have to be joined again after a restart.");
        }
        shared::XBusMessage saved{};   // the list of saved networks is another one now
        saved.magic_ = shared::XBUS_MAGIC;
        std::strncpy(saved.service_name_, "com.freebsdx.SavedWifi", sizeof(saved.service_name_) - 1);
        saved.opcode_ = static_cast<uint32_t>(shared::SavedWifiOpcode::SavedListChanged);
        BroadcastXBusMessage(saved);
    }

    if (joined) ConfigService::set("net.last_ssid", ssid);

    tellChanged();
}

// ── Disconnect ────────────────────────────────────────────────────────────────

void NetworkService::disconnect() noexcept {
    std::string wlan = findWlanInterface();
    if (wlan.empty()) return;
    (void)wpa::request(wlan, "DISCONNECT");
    g_left = true;
    std::cout << "[NetworkService] Disconnected\n";

    tellChanged();
}

// The Wi-Fi switch, off: the adapter too, not only its network. (It used to leave the
// network and nothing more: the radio stayed on, and its driver could be left jammed.)
void NetworkService::turnOff() noexcept {
    std::string wlan = findWlanInterface();
    if (wlan.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_power_mutex);
        (void)wpa::request(wlan, "DISCONNECT");
        g_left = true;
        if (setWlanUp(wlan, false)) LOG_INFO("Wi-Fi off ({})", wlan);
    }
    { std::lock_guard<std::mutex> lk(scan_mutex_); scan_cache_.clear(); }
    tellChanged();
}

// Wi-Fi on again (Quick Settings' tile): back to the saved network, as before it was
// turned off. (Turning it on used to do nothing: a network had to be chosen again.)
void NetworkService::reconnect() noexcept {
    std::string wlan = findWlanInterface();
    if (wlan.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_power_mutex);
        // Turned on where it's on already, with no network: it may not have started right.
        if (wlanIsUp(wlan) && !isJoined(wlan)) g_left = true;
        startAdapter(wlan);
        (void)wpa::request(wlan, "RECONNECT");
    }
    std::cout << "[NetworkService] Reconnecting\n";

    // Told once it's joined (or hasn't been in 20 s), with its address: "not connected"
    // meanwhile turned the switch off again under the finger.
    for (int i = 0; i < 100 && wlanIsUp(wlan); ++i) {
        const shared::NetworkStatus st = getStatus(true);
        if (st.is_connected_ && (g_test_wpa || std::strcmp(st.ip_address_, "0.0.0.0") != 0)) break;
        ::usleep(200 * 1000);
    }

    tellChanged();
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

bool NetworkService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                    const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Network") != 0) return false;
    static const bool test_wpa = [] {   // (a headless test's fake wpa_supplicant)
        const char* dir = HeadlessService::isHeadless() ? std::getenv("FBX_TEST_WPA") : nullptr;
        if (dir && *dir) { wpa::ctrlDir() = dir; g_test_wpa = true; }
        return true;
    }();
    (void)test_wpa;
    // A card that didn't start with the computer: a saved network isn't joined then, and nobody
    // may look at the list. Seen to once, a while after the desktop starts.
    static const bool looked = [] {
        if (HeadlessService::isHeadless()) return false;
        aside([] {
            ::sleep(20);
            const std::string wlan = findWlanInterface();
            if (wlan.empty() || !wlanIsUp(wlan) || isJoined(wlan) || scanning_.exchange(true)) return;
            try { scanBackground(); } catch (...) {}
            scanning_ = false;
        });
        return true;
    }();
    (void)looked;

    using namespace shared;
    XBusMessage response = msg;

    switch (static_cast<NetworkOpcode>(msg.opcode_)) {

    case NetworkOpcode::GetStatus: {
        NetworkStatus status = getStatus();
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &status, sizeof(status));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case NetworkOpcode::Scan: {
        // Start background scan and immediately return current cache page 0
        WifiScanRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t page = req.page_;

        // Page 0 starts a fresh background scan, unless it asks only for the last
        // results or one is running (its NetworkChanged brings the new list).
        if (page == 0 && !req.cached_only_ && !scanning_.exchange(true))
            aside([]() {
                try { scanBackground(); } catch (...) {}
                scanning_ = false;
            });

        WifiScanPage pg{};
        pg.page_  = page;
        {
            std::lock_guard<std::mutex> lk(scan_mutex_);
            pg.total_ = static_cast<uint32_t>(scan_cache_.size());
            if (page < scan_cache_.size()) {
                pg.valid_    = 1;
                pg.network_  = scan_cache_[page];
                pg.has_more_ = (page + 1 < scan_cache_.size()) ? 1u : 0u;
            }
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &pg, sizeof(pg));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case NetworkOpcode::Connect: {
        WifiConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        aside([req]() { try { connect(req); } catch (...) {} });
        break;
    }

    case NetworkOpcode::Disconnect:
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        aside([]() { try { disconnect(); } catch (...) {} });
        break;

    case NetworkOpcode::TurnOff:
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        aside([]() { try { turnOff(); } catch (...) {} });
        break;

    case NetworkOpcode::Reconnect:
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        aside([]() { try { reconnect(); } catch (...) {} });
        break;

    default:
        return false;
    }

    return true;
}

} // namespace fbx::xserver
