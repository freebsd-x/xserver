#pragma once

// xblued's per-adapter logic: bring-up, power, discovery, the device table and
// remote-name lookups. Pure state machine — it sends HCI packets through
// HciIo and reports changes through Callbacks; the daemon owns the socket and
// the unit test plugs in a recorder (same split as xsessiond's SeatController).
//
// Commands go out one at a time: the next waits for the previous one's
// Command Complete / Command Status (or kCommandTimeoutMs). Remote name
// requests wait until a discovery has finished (controllers do one or the
// other well, not both) and run one at a time too.

#include "xserver/hci.h"

#include <cerrno>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fbx::xserver::xblued {

struct Device {
    hci::BdAddr addr;
    uint32_t    cod = 0;
    std::string name;
    std::optional<int8_t> rssi;
    bool paired = false;
    bool connected = false;
    bool in_range = false;           // seen in the current / last discovery
    // For a remote name request.
    uint8_t  page_scan_rep_mode = 0;
    uint16_t clock_offset = 0;
};

class HciIo {
public:
    virtual ~HciIo() = default;
    virtual bool send(const hci::Packet& pkt) = 0;   // false: the adapter is gone
};

struct Callbacks {
    std::function<void()>              adapter_changed;   // present/powered/discovering/address
    std::function<void(const Device&)> device_found;      // new device or new name/RSSI
    std::function<void()>              discovery_done;
};

class Adapter {
public:
    static constexpr int64_t kCommandTimeoutMs = 2000;
    static constexpr int64_t kNameTimeoutMs    = 10000;
    static constexpr uint8_t kInquiryUnits     = 8;       // × 1.28 s ≈ 10 s
    // Major class computer, minor laptop.
    static constexpr uint32_t kClassOfDevice   = (0x01 << 8) | (0x03 << 2);

    Adapter(HciIo& io, Callbacks cb) : io_(io), cb_(std::move(cb)) {}

    // ── Adapter lifetime ─────────────────────────────────────────────────────
    // An adapter was opened: bring it up (reset, address, inquiry mode, class,
    // name, scans per the power setting).
    void attach(std::string node, std::string local_name, int64_t now) {
        present_ = true;
        node_ = std::move(node);
        discovering_ = false;
        queue_.clear();
        waiting_.reset();
        names_todo_.clear();
        name_in_flight_.reset();
        enqueue(hci::reset());
        enqueue(hci::readBdAddr());
        // Results with RSSI (1), not extended ones (2): asked for extended results, the
        // iMac's Broadcom (LMP 2.1) never passed on some devices' answers (a set-top box
        // seen in every scan in modes 0 and 1, in none of four in mode 2). Names come by
        // a remote name request after (as for results without one).
        enqueue(hci::writeInquiryMode(1));
        enqueue(hci::writeClassOfDevice(kClassOfDevice));
        enqueue(hci::writeLocalName(local_name));
        enqueue(hci::writeScanEnable(scanMode()));
        pump(now);
        changed();
    }

    // The adapter went away (unplugged, firmware reload, read error).
    void detach() {
        const bool was = present_;
        present_ = false;
        discovering_ = false;
        queue_.clear();
        waiting_.reset();
        names_todo_.clear();
        name_in_flight_.reset();
        for (auto& [a, d] : devices_) { d.connected = false; d.in_range = false; }
        if (was) changed();
    }

    // ── Requests ────────────────────────────────────────────────────────────
    int32_t setPowered(bool on, int64_t now) {
        if (!present_) return -ENODEV;
        if (on == powered_) return 0;
        powered_ = on;
        if (!on && discovering_) enqueue(hci::inquiryCancel());
        names_todo_.clear();
        enqueue(hci::writeScanEnable(scanMode()));
        pump(now);
        changed();
        return 0;
    }

    int32_t startDiscovery(int64_t now) {
        if (!present_) return -ENODEV;
        if (!powered_) return -ENETDOWN;
        if (discovering_) return 0;
        for (auto& [a, d] : devices_) d.in_range = false;
        discovering_ = true;
        enqueue(hci::inquiry(kInquiryUnits));
        pump(now);
        changed();
        return 0;
    }

    int32_t stopDiscovery(int64_t now) {
        if (!present_) return -ENODEV;
        if (!discovering_) return 0;
        enqueue(hci::inquiryCancel());
        pump(now);
        return 0;
    }

    // Remember a paired device (from the device database).
    void addKnown(Device d) {
        d.paired = true;
        d.in_range = false;
        d.connected = false;
        devices_[d.addr] = std::move(d);
    }

    // Drop a device. false: not known.
    bool forget(const hci::BdAddr& a) {
        if (name_in_flight_ && *name_in_flight_ == a) name_in_flight_.reset();
        std::erase(names_todo_, a);
        return devices_.erase(a) > 0;
    }

    // ── From the controller ─────────────────────────────────────────────────
    void onPacket(std::span<const uint8_t> pkt, int64_t now) {
        const auto e = hci::parseEvent(pkt);
        if (!e) return;
        switch (e->code) {
        case hci::ev::CommandComplete:
            if (auto c = hci::parseCommandComplete(*e)) onCommandComplete(*c, now);
            break;
        case hci::ev::CommandStatus:
            if (auto s = hci::parseCommandStatus(*e)) onCommandStatus(*s, now);
            break;
        case hci::ev::InquiryResult:
        case hci::ev::InquiryResultWithRssi:
        case hci::ev::ExtendedInquiryResult:
            for (auto& h : hci::parseInquiryResults(*e)) onHit(std::move(h));
            break;
        case hci::ev::InquiryComplete:
            finishDiscovery(now);
            break;
        case hci::ev::RemoteNameRequestComplete:
            if (auto r = hci::parseRemoteName(*e)) onRemoteName(*r, now);
            break;
        default:
            break;
        }
    }

    // Every loop pass: commands or name requests that never got an answer.
    void onTick(int64_t now) {
        if (waiting_ && now - waiting_->second >= kCommandTimeoutMs) {
            if (waiting_->first == hci::op::Inquiry) { discovering_ = false; changed(); }
            waiting_.reset();
            pump(now);
        }
        if (name_in_flight_ && now >= name_deadline_) {
            name_in_flight_.reset();
            nextName(now);
        }
    }

    // How long the loop may sleep (ms), -1 for no deadline.
    [[nodiscard]] int pollTimeoutMs(int64_t now) const {
        int64_t t = -1;
        auto take = [&](int64_t deadline) {
            int64_t left = deadline - now;
            if (left < 0) left = 0;
            if (t < 0 || left < t) t = left;
        };
        if (waiting_) take(waiting_->second + kCommandTimeoutMs);
        if (name_in_flight_) take(name_deadline_);
        return static_cast<int>(t);
    }

    // ── State ───────────────────────────────────────────────────────────────
    [[nodiscard]] bool present() const { return present_; }
    [[nodiscard]] bool powered() const { return powered_; }
    [[nodiscard]] bool discovering() const { return discovering_; }
    [[nodiscard]] const hci::BdAddr& address() const { return addr_; }
    [[nodiscard]] const std::string& node() const { return node_; }
    [[nodiscard]] const std::map<hci::BdAddr, Device>& devices() const { return devices_; }

private:
    uint8_t scanMode() const { return powered_ ? 0x02 : 0x00; }   // connectable while on

    void enqueue(hci::Packet p) { queue_.push_back(std::move(p)); }

    void pump(int64_t now) {
        while (!waiting_ && !queue_.empty()) {
            hci::Packet p = std::move(queue_.front());
            queue_.pop_front();
            const uint16_t opc = static_cast<uint16_t>(p[1] | (p[2] << 8));
            if (!io_.send(p)) { detach(); return; }
            waiting_ = std::make_pair(opc, now);
        }
    }

    bool settle(uint16_t opc, int64_t now) {
        if (!waiting_ || waiting_->first != opc) return false;
        waiting_.reset();
        pump(now);
        return true;
    }

    void onCommandComplete(const hci::CommandComplete& c, int64_t now) {
        if (c.opcode == hci::op::ReadBdAddr && c.status == 0 && c.ret.size() >= 6) {
            addr_ = hci::readAddr(c.ret);
            changed();
        } else if (c.opcode == hci::op::InquiryCancel && discovering_) {
            finishDiscovery(now);
        }
        settle(c.opcode, now);
    }

    void onCommandStatus(const hci::CommandStatus& s, int64_t now) {
        if (s.opcode == hci::op::Inquiry && s.status != 0 && discovering_) {
            discovering_ = false;                     // refused: nothing to wait for
            changed();
            if (cb_.discovery_done) cb_.discovery_done();
        } else if (s.opcode == hci::op::RemoteNameRequest && s.status != 0 && name_in_flight_) {
            name_in_flight_.reset();
            settle(s.opcode, now);
            nextName(now);
            return;
        }
        settle(s.opcode, now);
    }

    void onHit(hci::InquiryHit h) {
        auto [it, fresh] = devices_.try_emplace(h.addr);
        Device& d = it->second;
        d.addr = h.addr;
        d.cod = h.cod ? h.cod : d.cod;
        d.page_scan_rep_mode = h.page_scan_rep_mode;
        d.clock_offset = h.clock_offset;
        if (h.rssi) d.rssi = h.rssi;
        d.in_range = true;
        if (!h.name.empty()) d.name = std::move(h.name);
        else if (d.name.empty() && !queued(d.addr)) names_todo_.push_back(d.addr);
        (void)fresh;
        if (cb_.device_found) cb_.device_found(d);
    }

    bool queued(const hci::BdAddr& a) const {
        if (name_in_flight_ && *name_in_flight_ == a) return true;
        for (const auto& x : names_todo_) if (x == a) return true;
        return false;
    }

    void finishDiscovery(int64_t now) {
        if (!discovering_) return;
        discovering_ = false;
        changed();
        if (cb_.discovery_done) cb_.discovery_done();
        nextName(now);
    }

    void nextName(int64_t now) {
        if (name_in_flight_ || discovering_ || !powered_ || !present_) return;
        while (!names_todo_.empty()) {
            const hci::BdAddr a = names_todo_.front();
            names_todo_.pop_front();
            auto it = devices_.find(a);
            if (it == devices_.end() || !it->second.name.empty()) continue;
            name_in_flight_ = a;
            name_deadline_ = now + kNameTimeoutMs;
            enqueue(hci::remoteNameRequest(a, it->second.page_scan_rep_mode,
                                           static_cast<uint16_t>(it->second.clock_offset | 0x8000)));
            pump(now);
            return;
        }
    }

    void onRemoteName(const hci::RemoteName& r, int64_t now) {
        if (r.status == 0) {
            if (auto it = devices_.find(r.addr); it != devices_.end() && !r.name.empty()) {
                it->second.name = r.name;
                if (cb_.device_found) cb_.device_found(it->second);
            }
        }
        if (name_in_flight_ && *name_in_flight_ == r.addr) {
            name_in_flight_.reset();
            nextName(now);
        }
    }

    void changed() { if (cb_.adapter_changed) cb_.adapter_changed(); }

    HciIo&    io_;
    Callbacks cb_;
    bool present_ = false;
    bool powered_ = true;           // on unless the user turns it off
    bool discovering_ = false;
    std::string node_;
    hci::BdAddr addr_{};
    std::deque<hci::Packet> queue_;
    std::optional<std::pair<uint16_t, int64_t>> waiting_;   // opcode, sent at
    std::deque<hci::BdAddr> names_todo_;
    std::optional<hci::BdAddr> name_in_flight_;
    int64_t name_deadline_ = 0;
    std::map<hci::BdAddr, Device> devices_;
};

// ── Device database ─────────────────────────────────────────────────────────
// Paired devices, one per line: "AA:BB:CC:DD:EE:FF<TAB>cod-hex<TAB>name".
// Phase 1 only reads, forgets and rewrites it; pairing (phase 2) adds to it.

inline std::vector<Device> parseDeviceDb(std::string_view text) {
    std::vector<Device> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string_view::npos) eol = text.size();
        std::string_view line = text.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.empty() || line[0] == '#') continue;
        const size_t t1 = line.find('\t');
        if (t1 == std::string_view::npos) continue;
        const size_t t2 = line.find('\t', t1 + 1);
        auto addr = hci::BdAddr::parse(line.substr(0, t1));
        if (!addr) continue;
        Device d;
        d.addr = *addr;
        std::string_view cod = line.substr(t1 + 1, (t2 == std::string_view::npos ? line.size() : t2) - t1 - 1);
        for (char c : cod) {
            int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                  : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (v < 0) { d.cod = 0; break; }
            d.cod = d.cod * 16 + static_cast<uint32_t>(v);
        }
        if (t2 != std::string_view::npos) d.name = std::string(line.substr(t2 + 1));
        d.paired = true;
        out.push_back(std::move(d));
    }
    return out;
}

inline std::string formatDeviceDb(const std::map<hci::BdAddr, Device>& devices) {
    std::string out = "# xblued paired devices: address, class of device, name\n";
    for (const auto& [a, d] : devices) {
        if (!d.paired) continue;
        char cod[16];
        std::snprintf(cod, sizeof(cod), "%06x", d.cod & 0xFFFFFF);
        std::string name;
        for (char c : d.name) name += (c == '\n' || c == '\t') ? ' ' : c;
        out += a.str() + "\t" + cod + "\t" + name + "\n";
    }
    return out;
}

}  // namespace fbx::xserver::xblued
