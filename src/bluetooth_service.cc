#include "xserver/aside.h"
#include "xserver/bluetooth_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/shell_util.h"
#include "xserver/async_shell.h"
#include "xserver/hci.h"
#include "xserver/xblued_client.h"
#include "xserver/bluetooth_audio.h"
#include <chrono>
#include <poll.h>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <thread>
#include <regex>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

// ── xblued ────────────────────────────────────────────────────────────────────
// With xblued (FreeBSD-X's Bluetooth daemon, root) installed, everything it
// does goes to it: adapter state, power, discovery, the device list, forget.
// Requests use one connection (called from the event loop; xblued answers at
// once). Its events — devices found while scanning — come in on a second
// connection read by a background thread and go out as the usual DeviceFound
// broadcasts. Without xblued the old hccontrol path below still works. Connect
// pairs a device that isn't yet (the shell has no separate Pair button).
namespace {

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::mutex g_xb_mutex;
std::unique_ptr<xblued::Client> g_xb;          // requests
int64_t g_xb_next_try = 0;

// The request connection, (re)connecting at most every 5 s. Hold g_xb_mutex.
xblued::Client* xbluedLocked() {
    if (g_xb && g_xb->broken()) g_xb.reset();
    if (!g_xb && steadyMs() >= g_xb_next_try) {
        g_xb_next_try = steadyMs() + 5000;
        g_xb = xblued::Client::connect();
        if (g_xb) g_xb->keepPushes(false);
    }
    return g_xb.get();
}

uint32_t rssiPercent(const xblued::DeviceInfo& d) {
    if (!(d.flags & xblued::kDevHasRssi)) return 0;
    const int dbm = std::clamp<int>(d.rssi, -100, -40);   // -100 dBm → 0, -40 dBm → 100
    return static_cast<uint32_t>((dbm + 100) * 100 / 60);
}

shared::BluetoothDevice toShared(const xblued::DeviceInfo& d) {
    shared::BluetoothDevice out{};
    hci::BdAddr a;
    std::memcpy(a.b.data(), d.addr, 6);
    const std::string addr = a.str();
    std::strncpy(out.addr_.str_, addr.c_str(), sizeof(out.addr_.str_) - 1);
    const char* name = d.name[0] ? d.name : addr.c_str();
    std::strncpy(out.name_, name, sizeof(out.name_) - 1);
    out.paired_    = (d.flags & xblued::kDevPaired) ? 1u : 0u;
    out.connected_ = (d.flags & xblued::kDevConnected) ? 1u : 0u;
    out.rssi_      = rssiPercent(d);
    return out;
}

void broadcastDevice(shared::BluetoothOpcode op, const shared::BluetoothDevice& d) {
    shared::XBusMessage b{};
    b.magic_ = shared::XBUS_MAGIC;
    std::strncpy(b.service_name_, "com.freebsdx.Bluetooth", sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(b.payload_, &d, sizeof(d));
    BroadcastXBusMessage(b);
}

// Background: xblued's events → XBus broadcasts. Reconnects if xblued restarts.
void startXbluedEvents() {
    static std::once_flag once;
    std::call_once(once, [] {
        aside([] {
            for (;;) {
                auto c = xblued::Client::connect();
                if (!c) { std::this_thread::sleep_for(std::chrono::seconds(5)); continue; }
                while (!c->broken()) {
                    pollfd p{c->fd(), POLLIN, 0};
                    (void)::poll(&p, 1, 1000);
                    if (!c->pump()) break;
                    while (auto m = c->nextPush()) {
                        const auto kind = static_cast<xblued::Reply>(m->hdr.kind);
                        if ((kind == xblued::Reply::DeviceFound || kind == xblued::Reply::DeviceChanged) &&
                            m->payload.size() == sizeof(xblued::DeviceInfo)) {
                            xblued::DeviceInfo d{};
                            std::memcpy(&d, m->payload.data(), sizeof(d));
                            broadcastDevice(kind == xblued::Reply::DeviceFound ? shared::BluetoothOpcode::DeviceFound
                                                                               : shared::BluetoothOpcode::DeviceChanged,
                                            toShared(d));
                            if (kind == xblued::Reply::DeviceChanged)
                                bluetoothaudio::deviceChanged(d.addr, d.cod, d.flags & xblued::kDevPaired,
                                                              d.flags & xblued::kDevConnected,
                                                              std::string(d.name, strnlen(d.name, sizeof(d.name))));
                        } else if (kind == xblued::Reply::AdapterChanged && m->payload.size() == sizeof(xblued::AdapterInfo)) {
                            // Power on or off, a scan begun or over: Settings shows "Scanning…" by it.
                            xblued::AdapterInfo a{};
                            std::memcpy(&a, m->payload.data(), sizeof(a));
                            shared::BluetoothState st{};
                            st.present_  = a.present;
                            st.enabled_  = a.present && a.powered;
                            st.scanning_ = a.discovering;
                            shared::XBusMessage b{};
                            b.magic_ = shared::XBUS_MAGIC;
                            std::strncpy(b.service_name_, "com.freebsdx.Bluetooth", sizeof(b.service_name_) - 1);
                            b.opcode_ = static_cast<uint32_t>(shared::BluetoothOpcode::StateChanged);
                            std::memcpy(b.payload_, &st, sizeof(st));
                            BroadcastXBusMessage(b);
                        } else if (kind == xblued::Reply::PairingCode && m->payload.size() == sizeof(xblued::CodeInfo)) {
                            // (Said by who asked for the pairing: Settings, or the panel.)
                            xblued::CodeInfo c{};
                            std::memcpy(&c, m->payload.data(), sizeof(c));
                            hci::BdAddr a;
                            std::memcpy(a.b.data(), c.addr, 6);
                            shared::BluetoothPairingCode code{};
                            std::strncpy(code.addr_.str_, a.str().c_str(), sizeof(code.addr_.str_) - 1);
                            std::memcpy(code.code_, c.code, std::min(sizeof(code.code_), sizeof(c.code)) - 1);
                            shared::XBusMessage b{};
                            b.magic_ = shared::XBUS_MAGIC;
                            std::strncpy(b.service_name_, "com.freebsdx.Bluetooth", sizeof(b.service_name_) - 1);
                            b.opcode_ = static_cast<uint32_t>(shared::BluetoothOpcode::PairingCode);
                            std::memcpy(b.payload_, &code, sizeof(code));
                            BroadcastXBusMessage(b);
                        } else if (kind == xblued::Reply::PairingDone && m->payload.size() == 6) {
                            hci::BdAddr a;
                            std::memcpy(a.b.data(), m->payload.data(), 6);
                            std::cout << "[BluetoothService] xblued: pairing with " << a.str() << ": "
                                      << (m->hdr.result == 0 ? std::string("done") : std::strerror(-m->hdr.result)) << "\n";
                            shared::BluetoothPairingDone done{};
                            std::strncpy(done.addr_.str_, a.str().c_str(), sizeof(done.addr_.str_) - 1);
                            done.result_ = m->hdr.result;
                            shared::XBusMessage b{};
                            b.magic_ = shared::XBUS_MAGIC;
                            std::strncpy(b.service_name_, "com.freebsdx.Bluetooth", sizeof(b.service_name_) - 1);
                            b.opcode_ = static_cast<uint32_t>(shared::BluetoothOpcode::PairingDone);
                            std::memcpy(b.payload_, &done, sizeof(done));
                            BroadcastXBusMessage(b);
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        });
    });
}

}  // namespace

std::atomic<bool> BluetoothService::scanning_{false};
std::vector<shared::BluetoothDevice> BluetoothService::known_devices_;
std::mutex BluetoothService::devices_mutex_;

// ── CLI helpers ───────────────────────────────────────────────────────────────

// The first USB adapter's HCI node: ubt0 makes "ubt0hci" (as xblued's default,
// XBLUED_NODE). It was "hci0", which FreeBSD never names one, so without xblued
// every hccontrol here timed out.
namespace { constexpr const char* kNode = "ubt0hci"; }

std::string BluetoothService::runCmd(std::vector<std::string> args) noexcept {
    // Async + cached: hccontrol can hang on a wedged adapter, and this runs on
    // the compositor's single event-loop thread — never block it.
    return g_asyncShell.get(std::move(args));
}

bool BluetoothService::adapterPresent() noexcept {
    return g_asyncShell.succeeded({"hccontrol", "-n", kNode, "read_bd_addr"}, 4, std::chrono::seconds(10));   // cached exit status
}

bool BluetoothService::adapterEnabled() noexcept {
    return g_asyncShell.succeeded({"hccontrol", "-n", kNode, "read_local_supported_features"}, 4, std::chrono::seconds(10));
}

void BluetoothService::setEnabled(bool on) noexcept {
    if (on) {
        runDetached({"service", "bluetooth", "start", "ubt0"});
        std::cout << "[BluetoothService] Adapter enabled\n";
    } else {
        runDetached({"service", "bluetooth", "stop", "ubt0"});
        std::cout << "[BluetoothService] Adapter disabled\n";
    }
}

shared::BluetoothState BluetoothService::getState() noexcept {
    shared::BluetoothState st{};
    st.present_  = adapterPresent()  ? 1u : 0u;
    st.enabled_  = adapterEnabled()  ? 1u : 0u;
    st.scanning_ = scanning_.load()  ? 1u : 0u;
    return st;
}

// Parse `hccontrol -n ubt0hci read_stored_link_key` and `hccontrol inquiry` output.
// Each paired entry looks like:
//   BD_ADDR: 00:11:22:33:44:55
//   (name may follow in a subsequent line)
std::vector<shared::BluetoothDevice> BluetoothService::listDevices() noexcept {
    std::vector<shared::BluetoothDevice> devs;
    { std::lock_guard<std::mutex> lk(devices_mutex_); devs = known_devices_; }

    // Augment with paired keys from the host controller store
    std::string keys_out = runCmd({"hccontrol", "-n", kNode, "read_stored_link_key"});
    std::istringstream ss(keys_out);
    std::string line;
    std::regex addr_re(R"(BD_ADDR:\s*([0-9a-fA-F:]{17}))");
    while (std::getline(ss, line)) {
        std::smatch m;
        if (!std::regex_search(line, m, addr_re)) continue;
        std::string addr = m[1].str();
        // Check if already in list
        bool found = false;
        for (auto& d : devs)
            if (std::strncmp(d.addr_.str_, addr.c_str(), 17) == 0) {
                d.paired_ = 1;
                found = true;
                break;
            }
        if (!found) {
            shared::BluetoothDevice d{};
            std::strncpy(d.addr_.str_, addr.c_str(), sizeof(d.addr_.str_) - 1);
            std::strncpy(d.name_, addr.c_str(), sizeof(d.name_) - 1); // addr as fallback name
            d.paired_    = 1;
            d.connected_ = 0;
            devs.push_back(d);
        }
    }
    return devs;
}

// ── Background scan ───────────────────────────────────────────────────────────

void BluetoothService::runScan() noexcept {
    scanning_ = true;
    std::cout << "[BluetoothService] Inquiry started\n";

    // hccontrol inquiry runs for ~10s and prints one device per block:
    //   Inquiry result, num_responses=1
    //   BD_ADDR: 00:11:22:33:44:55
    //   Page Scan Rep. Mode: 0x01
    //   Class: ...
    //   Clock offset: 0x...
    // (Waited for here, on the scan's own thread. The cached runner, runCmd(), is for the
    // compositor's thread: it answers at once with what it had, empty the first time, and the
    // scan ended in a moment having found nothing.)
    std::string out = spawnArgvCapture({"hccontrol", "-n", kNode, "inquiry"}, {.timeout_sec = 20});

    std::istringstream ss(out);
    std::string line;
    std::regex addr_re(R"(BD_ADDR:\s*([0-9a-fA-F:]{17}))");
    std::regex name_re(R"(Name:\s*(.+))");

    shared::BluetoothDevice cur{};
    bool have_dev = false;

    auto flush = [&]() {
        if (!have_dev) return;
        // Resolve name via hccontrol remote_name_request (best-effort, quick timeout)
        if (std::strncmp(cur.name_, cur.addr_.str_, 17) == 0) {
            std::string nc = spawnArgvCapture({"hccontrol", "-n", kNode, "remote_name_request", cur.addr_.str_}, {.timeout_sec = 6});
            std::smatch nm;
            if (std::regex_search(nc, nm, name_re))
                std::strncpy(cur.name_, nm[1].str().c_str(), sizeof(cur.name_) - 1);
        }
        // Mark paired if we have a stored link key for this address
        {
            std::lock_guard<std::mutex> lk(devices_mutex_);
            for (const auto& k : known_devices_)
                if (std::strncmp(k.addr_.str_, cur.addr_.str_, 17) == 0)
                    cur.paired_ = k.paired_;
        }

        // Broadcast DeviceFound
        shared::XBusMessage bcast{};
        bcast.magic_ = shared::XBUS_MAGIC;
        std::strncpy(bcast.service_name_, "com.freebsdx.Bluetooth",
                     sizeof(bcast.service_name_) - 1);
        bcast.opcode_ = static_cast<uint32_t>(shared::BluetoothOpcode::DeviceFound);
        std::memcpy(bcast.payload_, &cur, sizeof(cur));
        BroadcastXBusMessage(bcast);

        // Keep in known_devices_ for ListDevices
        {
            std::lock_guard<std::mutex> lk(devices_mutex_);
            bool found = false;
            for (auto& d : known_devices_)
                if (std::strncmp(d.addr_.str_, cur.addr_.str_, 17) == 0) {
                    d = cur; found = true; break;
                }
            if (!found) known_devices_.push_back(cur);
        }

        cur = {};
        have_dev = false;
    };

    while (std::getline(ss, line)) {
        std::smatch m;
        if (std::regex_search(line, m, addr_re)) {
            flush();
            std::strncpy(cur.addr_.str_, m[1].str().c_str(), sizeof(cur.addr_.str_) - 1);
            std::strncpy(cur.name_,      m[1].str().c_str(), sizeof(cur.name_) - 1);
            have_dev = true;
        }
    }
    flush();

    scanning_ = false;
    std::cout << "[BluetoothService] Inquiry complete\n";
}

std::optional<bool> BluetoothService::isOn() noexcept try {
    std::lock_guard<std::mutex> lk(g_xb_mutex);
    xblued::Client* xb = xbluedLocked();
    const auto a = xb ? xb->state() : std::nullopt;
    if (!a || !a->present) return std::nullopt;
    return a->powered != 0;
} catch (...) { return std::nullopt; }

bool BluetoothService::setOn(bool on) noexcept try {
    std::lock_guard<std::mutex> lk(g_xb_mutex);
    xblued::Client* xb = xbluedLocked();
    return xb && xb->setPowered(on) == 0;
} catch (...) { return false; }

// ── Through xblued ────────────────────────────────────────────────────────────
// true = handled (replied); false = xblued isn't there (the legacy path then).
bool BluetoothService::processWithXblued(const std::shared_ptr<IpcSocket>& client,
                                         const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    const auto op = static_cast<BluetoothOpcode>(msg.opcode_);
    std::lock_guard<std::mutex> lk(g_xb_mutex);
    xblued::Client* xb = xbluedLocked();
    if (!xb) return false;

    XBusMessage resp = msg;
    std::memset(resp.payload_, 0, sizeof(resp.payload_));
    auto stateReply = [&]() -> bool {
        auto a = xb->state();
        if (!a) return false;
        BluetoothState st{};
        st.present_  = a->present;
        st.enabled_  = a->present && a->powered;
        st.scanning_ = a->discovering;
        std::memcpy(resp.payload_, &st, sizeof(st));
        return true;
    };
    auto send = [&] { (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)}); };

    switch (op) {
    case BluetoothOpcode::GetState:
        if (!stateReply()) return false;
        send();
        return true;
    case BluetoothOpcode::SetEnabled: {
        BluetoothEnableRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const int32_t r = xb->setPowered(req.enabled_ != 0);
        if (r == -EIO) return false;
        std::cout << "[BluetoothService] xblued: power " << (req.enabled_ ? "on" : "off")
                  << " (" << r << ")\n";
        if (!stateReply()) return false;
        send();
        return true;
    }
    case BluetoothOpcode::Scan: {
        const int32_t r = xb->startDiscovery();
        if (r == -EIO) return false;
        if (r != 0) std::cout << "[BluetoothService] xblued: discovery refused (" << r << ")\n";
        send();
        return true;
    }
    case BluetoothOpcode::StopScan:
        if (xb->stopDiscovery() == -EIO) return false;
        send();
        return true;
    case BluetoothOpcode::ListDevices: {
        auto devs = xb->devices();
        if (!devs) return false;
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        BluetoothDevicePage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(devs->size());
        if (page < devs->size()) {
            pg.count_      = 1;
            pg.devices_[0] = toShared((*devs)[page]);
            pg.has_more_   = (page + 1 < devs->size()) ? 1u : 0u;
        }
        std::memcpy(resp.payload_, &pg, sizeof(pg));
        send();
        return true;
    }
    case BluetoothOpcode::Pair:
    case BluetoothOpcode::Connect:
    case BluetoothOpcode::Disconnect: {
        if (!(xb->caps() & xblued::kCapPairing)) return false;     // an xblued from before pairing
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.addr_.str_[sizeof(req.addr_.str_) - 1] = '\0';
        auto a = hci::BdAddr::parse(req.addr_.str_);
        if (!a) { send(); return true; }
        const int32_t r = op == BluetoothOpcode::Pair      ? xb->pair(a->b.data())
                        : op == BluetoothOpcode::Connect   ? xb->connect(a->b.data())
                                                           : xb->disconnect(a->b.data());
        if (r == -EIO) return false;
        std::cout << "[BluetoothService] xblued: "
                  << (op == BluetoothOpcode::Pair ? "pair " : op == BluetoothOpcode::Connect ? "connect " : "disconnect ")
                  << req.addr_.str_ << " (" << r << ")\n";
        send();
        return true;
    }
    case BluetoothOpcode::Forget: {
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.addr_.str_[sizeof(req.addr_.str_) - 1] = '\0';
        auto a = hci::BdAddr::parse(req.addr_.str_);
        if (!a) { send(); return true; }
        const int32_t r = xb->forget(a->b.data());
        if (r == -EIO) return false;
        std::cout << "[BluetoothService] xblued: forget " << req.addr_.str_ << " (" << r << ")\n";
        if (r == 0) {      // (it isn't xblued's to tell of any more: every list drops it, and its sound ends)
            bluetoothaudio::deviceChanged(a->b.data(), 0, false, false, "");
            BluetoothDevice gone{};
            gone.addr_ = req.addr_;
            broadcastDevice(BluetoothOpcode::DeviceChanged, gone);
        }
        send();
        return true;
    }
    default:
        return false;
    }
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

void BluetoothService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                      const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    XBusMessage resp = msg;

    startXbluedEvents();
    if (processWithXblued(client, msg)) return;

    switch (static_cast<BluetoothOpcode>(msg.opcode_)) {

    case BluetoothOpcode::GetState: {
        BluetoothState st = getState();
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::SetEnabled: {
        BluetoothEnableRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        setEnabled(req.enabled_ != 0);
        BluetoothState st = getState();
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::Scan: {
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (!scanning_) {
            aside([]() { try { runScan(); } catch (...) {} });
        }
        break;
    }

    case BluetoothOpcode::StopScan:
        scanning_ = false; // runScan() checks this; inquiry will still finish
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;

    case BluetoothOpcode::ListDevices: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        auto devs = listDevices();
        BluetoothDevicePage pg{};
        pg.page_     = page;
        pg.total_    = static_cast<uint32_t>(devs.size());
        pg.has_more_ = 0;
        if (page < devs.size()) {
            pg.count_      = 1;
            pg.devices_[0] = devs[page];
            pg.has_more_   = (page + 1 < devs.size()) ? 1u : 0u;
        }
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &pg, sizeof(pg));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::Connect: {
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (!isValidMacAddress(req.addr_.str_)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }
        // Connect HID device via bthidcontrol
        (void)spawnArgvRun({"bthidcontrol", "-a", req.addr_.str_, "-c", "/etc/bluetooth/bthidd.conf", "connect"}, 10);
        std::cout << "[BluetoothService] Connect: " << req.addr_.str_ << "\n";
        {
            const std::lock_guard lk(devices_mutex_);   // (a scan may be adding to them)
            for (auto& d : known_devices_)
                if (std::strncmp(d.addr_.str_, req.addr_.str_, 17) == 0) d.connected_ = 1;
        }
        // Broadcast DeviceChanged
        XBusMessage bcast = resp;
        bcast.opcode_ = static_cast<uint32_t>(BluetoothOpcode::DeviceChanged);
        BroadcastXBusMessage(bcast);
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::Disconnect: {
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (!isValidMacAddress(req.addr_.str_)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }
        (void)spawnArgvRun({"bthidcontrol", "-a", req.addr_.str_, "-c", "/etc/bluetooth/bthidd.conf", "disconnect"}, 10);
        std::cout << "[BluetoothService] Disconnect: " << req.addr_.str_ << "\n";
        {
            const std::lock_guard lk(devices_mutex_);   // (a scan may be adding to them)
            for (auto& d : known_devices_)
                if (std::strncmp(d.addr_.str_, req.addr_.str_, 17) == 0) d.connected_ = 0;
        }
        XBusMessage bcast = resp;
        bcast.opcode_ = static_cast<uint32_t>(BluetoothOpcode::DeviceChanged);
        BroadcastXBusMessage(bcast);
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::Pair: {
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (!isValidMacAddress(req.addr_.str_)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }
        // Initiate pairing: hccontrol create_connection + hcsecd handles key exchange
        (void)spawnArgvRun({"hccontrol", "-n", kNode, "create_connection", req.addr_.str_}, 10);
        std::cout << "[BluetoothService] Pair: " << req.addr_.str_ << "\n";
        {
            const std::lock_guard lk(devices_mutex_);   // (a scan may be adding to them)
            for (auto& d : known_devices_)
                if (std::strncmp(d.addr_.str_, req.addr_.str_, 17) == 0) d.paired_ = 1;
        }
        XBusMessage bcast = resp;
        bcast.opcode_ = static_cast<uint32_t>(BluetoothOpcode::DeviceChanged);
        BroadcastXBusMessage(bcast);
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BluetoothOpcode::Forget: {
        BluetoothDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (!isValidMacAddress(req.addr_.str_)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }
        // Remove stored link key
        (void)spawnArgvRun({"hccontrol", "-n", kNode, "delete_stored_link_key", req.addr_.str_}, 10);
        std::cout << "[BluetoothService] Forget: " << req.addr_.str_ << "\n";
        {
            const std::lock_guard lk(devices_mutex_);
            std::erase_if(known_devices_, [&req](const BluetoothDevice& d) { return std::strncmp(d.addr_.str_, req.addr_.str_, 17) == 0; });
        }
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[BluetoothService] Unknown opcode: 0x"
                  << std::hex << msg.opcode_ << "\n";
        break;
    }
}

} // namespace fbx::xserver
