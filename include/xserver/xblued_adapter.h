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
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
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
    // For a remote name request or a connection; until an inquiry result says,
    // R1 (most devices' mode: paged long enough for R0 ones too).
    uint8_t  page_scan_rep_mode = 1;
    uint16_t clock_offset = 0;
    // From pairing: the link key it's known by (kept in the database), and the
    // connection while there is one.
    std::optional<hci::LinkKey> link_key;
    uint8_t key_type = 0;
    std::optional<uint16_t> handle;
    bool encrypted = false;          // the link, with its key: it's who it says it is
    uint8_t gone_why = 0;            // why its last link ended (the HCI's reason: 0x08 out of range, 0x13 it did, 0x16 we did)
    bool ours = false;               // we asked for this connection (it didn't come by itself)
};

class HciIo {
public:
    virtual ~HciIo() = default;
    virtual bool send(const hci::Packet& pkt) = 0;   // false: the adapter is gone
    // The bring-up has read what the kernel's HCI layer (ng_hci) keeps of the
    // controller (address, features, buffer sizes): tell it it may use it again.
    // (A reset leaves it "not ready", and then every L2CAP connection is refused.)
    virtual void initNode() {}
};

struct Callbacks {
    std::function<void()>              adapter_changed;   // present/powered/discovering/address
    std::function<void(const Device&)> device_found;      // new device or new name/RSSI
    std::function<void()>              discovery_done;
    std::function<void(const Device&)> device_changed = nullptr;   // paired / connected / its key
    // A pair() ended: 0, or a negative errno (-EHOSTDOWN not reached, -EACCES refused,
    // -ETIMEDOUT, -ECONNRESET the link dropped, -ENODEV the adapter went, -EBUSY a
    // link to it that never went away).
    std::function<void(const hci::BdAddr&, int32_t)> pairing_done = nullptr;
    // To be typed on the device being paired, a keyboard: digits, then Enter.
    std::function<void(const hci::BdAddr&, const std::string&)> pairing_code = nullptr;
    std::function<void(const Device&)> link_changed = nullptr;     // up, down, or its encryption
};

class Adapter {
public:
    static constexpr int64_t kCommandTimeoutMs = 2000;
    static constexpr int64_t kNameTimeoutMs    = 10000;
    static constexpr uint8_t kInquiryUnits     = 8;       // × 1.28 s ≈ 10 s
    static constexpr int64_t kPairTimeoutMs    = 40000;   // connect, pair, keys
    static constexpr int64_t kTypeTimeoutMs    = 60000;   // for the user to type the code
    static constexpr int64_t kCallTimeoutMs    = 15000;   // (paging gives up after 5 s)
    static constexpr int64_t kConnectRetryMs   = 1000;    // after "a connection already exists"
    static constexpr int     kConnectTries     = 5;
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
        calling_.reset();
        if (pairing_) finishPairing(-ENODEV);
        enqueue(hci::reset());
        enqueue(hci::readBdAddr());
        enqueue(hci::readLocalFeatures());
        enqueue(hci::readBufferSize());
        // Results with RSSI (1), not extended ones (2): asked for extended results, the
        // iMac's Broadcom (LMP 2.1) never passed on some devices' answers (a set-top box
        // seen in every scan in modes 0 and 1, in none of four in mode 2). Names come by
        // a remote name request after (as for results without one).
        enqueue(hci::writeInquiryMode(1));
        // Secure Simple Pairing (2.1): its events, and the mode on. (A controller
        // without it refuses both; pairing then is by PIN.)
        enqueue(hci::setEventMask(hci::kEventMask));
        enqueue(hci::writeSimplePairingMode(true));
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
        calling_.reset();
        for (auto& [a, d] : devices_) { d.connected = d.encrypted = d.ours = false; d.in_range = false; d.handle.reset(); }
        securing_.clear();
        if (pairing_) finishPairing(-ENODEV);
        if (was) changed();
    }

    // ── Requests ────────────────────────────────────────────────────────────
    int32_t setPowered(bool on, int64_t now) {
        if (!present_) return -ENODEV;
        if (on == powered_) return 0;
        powered_ = on;
        if (!on) stopCalling();
        if (!on && discovering_) enqueue(hci::inquiryCancel());
        names_todo_.clear();
        if (!on) {
            // Off ends the links too (scans alone off, earbuds stayed on until they
            // gave up by themselves), and remembers which to call back when it's on:
            // the paired ones, sound devices first.
            rejoin_.clear();
            for (const auto& [a, d] : devices_) {
                if (!d.handle) continue;
                if (d.paired && d.link_key) rejoin_.insert(isAudio(d) ? rejoin_.begin() : rejoin_.end(), a);
                enqueue(hci::disconnect(*d.handle));
            }
        }
        enqueue(hci::writeScanEnable(scanMode()));
        // On: the one it was playing to, or the first of them, is called back, as a
        // phone does. (Most earbuds don't call back by themselves once let go.)
        if (on && !rejoin_.empty() && !pairing_) {
            const hci::BdAddr a = rejoin_.front();
            rejoin_.clear();
            if (const auto it = devices_.find(a); it != devices_.end() && it->second.paired && !it->second.handle) {
                pump(now);
                changed();
                pair(a, now, false);
                return 0;
            }
        }
        pump(now);
        changed();
        return 0;
    }
    [[nodiscard]] static bool isAudio(const Device& d) { return (d.cod >> 8 & 0x1f) == 0x04; }

    int32_t startDiscovery(int64_t now) {
        if (!present_) return -ENODEV;
        if (!powered_) return -ENETDOWN;
        if (discovering_) return 0;
        for (auto& [a, d] : devices_) d.in_range = false;
        discovering_ = true;
        stopCalling();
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

    // Pair with `a` (asked for by the user): connect, authenticate, and answer the
    // pairing as a device with no screen or keys (Secure Simple Pairing "Just Works";
    // a legacy one gets PIN 0000). Pairing is accepted only while it's been asked for,
    // for that device: anything else nearby asking to pair is refused. The result
    // comes by pairing_done. With `fresh` false (connect()) a key it's known by is
    // kept and given when the device asks; it pairs only if it has none.
    int32_t pair(const hci::BdAddr& a, int64_t now, bool fresh = true) {
        if (!present_) return -ENODEV;
        if (!powered_) return -ENETDOWN;
        if (pairing_) return -EBUSY;
        Device& d = devices_[a];
        d.addr = a;
        if (fresh) d.link_key.reset();   // (asked again: a new key, not the old one)
        pairing_ = Pairing{a, now + kPairTimeoutMs, d.handle};
        if (discovering_) enqueue(hci::inquiryCancel());
        if (calling_ && *calling_ != a) stopCalling();
        if (d.handle) enqueue(hci::authenticationRequested(*d.handle));
        else if (!name_in_flight_ && !calling_) sendConnect(now);
        // else: a name request holds a link of its own (to this device or another):
        // connecting now gets "a connection already exists". After it, then; so with a call().
        pump(now);
        return 0;
    }

    // Connect to `a`: a paired device with its key, any other by pairing.
    int32_t connect(const hci::BdAddr& a, int64_t now) {
        if (const auto it = devices_.find(a); it != devices_.end() && it->second.connected && it->second.paired) return 0;
        return pair(a, now, false);
    }

    // Connect to a paired device nobody asked for just now: one that waits to be called. Whatever
    // is asked for comes before it, and nothing is said when it isn't there. Once connected it
    // proves its key, as one that came by itself does. false: not now.
    bool call(const hci::BdAddr& a, int64_t now) {
        const auto it = devices_.find(a);
        if (!present_ || !powered_ || pairing_ || discovering_ || name_in_flight_ || calling_ || waiting_ || !names_todo_.empty()) return false;
        if (it == devices_.end() || !it->second.paired || !it->second.link_key || it->second.handle) return false;
        calling_ = a;
        call_deadline_ = now + kCallTimeoutMs;
        enqueueConnect(it->second);
        pump(now);
        return true;
    }

    // End the link to `a`. -ENOTCONN if there's none.
    int32_t disconnect(const hci::BdAddr& a, int64_t now) {
        const auto it = devices_.find(a);
        if (it == devices_.end() || !it->second.handle) return -ENOTCONN;
        enqueue(hci::disconnect(*it->second.handle));
        pump(now);
        return 0;
    }

    // Have a paired device that connected by itself prove it has its key, and encrypt the link.
    // (link_changed says when; one that can't is disconnected.)
    void secure(const hci::BdAddr& a, int64_t now) {
        const auto it = devices_.find(a);
        if (it == devices_.end() || !it->second.handle || !it->second.link_key || it->second.encrypted || pairingWith(a)) return;
        if (!securing_.insert(*it->second.handle).second) return;
        enqueue(hci::authenticationRequested(*it->second.handle));
        pump(now);
    }

    [[nodiscard]] bool pairing() const { return pairing_.has_value(); }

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
        if (pairing_ && pairing_->addr == a) finishPairing(-ECANCELED);
        if (calling_ == a) stopCalling();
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
        case hci::ev::ConnectionComplete:
            if (auto c = hci::parseConnectionComplete(*e)) onConnected(*c, now);
            break;
        case hci::ev::DisconnectionComplete:
            if (auto h = hci::parseHandleStatus(*e)) onDisconnected(*h);
            break;
        case hci::ev::AuthenticationComplete:
            if (auto h = hci::parseHandleStatus(*e)) onAuthenticated(*h, now);
            break;
        case hci::ev::EncryptionChange:
            if (auto c = hci::parseEncryptionChange(*e)) onEncryption(*c);
            break;
        case hci::ev::LinkKeyNotification:
            if (auto k = hci::parseLinkKeyNotification(*e)) onLinkKey(*k);
            break;
        case hci::ev::LinkKeyRequest:
        case hci::ev::PinCodeRequest:
        case hci::ev::IoCapabilityRequest:
        case hci::ev::UserConfirmationRequest:
        case hci::ev::UserPasskeyRequest:
        case hci::ev::UserPasskeyNotification:
        case hci::ev::SimplePairingComplete:
            if (auto a = hci::eventAddr(*e)) onPairingQuestion(e->code, *a, e->params, now);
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
        if (calling_ && now >= call_deadline_) { calling_.reset(); nextName(now); }
        if (pairing_ && now >= pairing_->deadline) finishPairing(-ETIMEDOUT);
        else if (pairing_ && pairing_->retry_at && now >= pairing_->retry_at) { pairing_->retry_at = 0; sendConnect(now); }
        if (namesWaiting()) nextName(now);              // (held back while pairing)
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
        if (calling_) take(call_deadline_);
        if (pairing_) take(pairing_->deadline);
        if (pairing_ && pairing_->retry_at) take(pairing_->retry_at);
        if (namesWaiting()) take(now);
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
        } else if (c.opcode == hci::op::ReadBufferSize && waiting_ && waiting_->first == c.opcode) {
            io_.initNode();
        }
        settle(c.opcode, now);
    }

    void onCommandStatus(const hci::CommandStatus& s, int64_t now) {
        if (calling_ && s.opcode == hci::op::CreateConnection) {
            settle(s.opcode, now);
            if (s.status != 0) { calling_.reset(); nextName(now); }
            return;
        }
        if (pairing_ && s.opcode == hci::op::CreateConnection && s.status == 0x0B &&
            pairing_->tries < kConnectTries) {
            // A connection already exists (a name request's, ours or the device's
            // own, still closing): try again in a moment.
            settle(s.opcode, now);
            pairing_->retry_at = now + kConnectRetryMs;
            return;
        }
        if (pairing_ && s.status != 0 && (s.opcode == hci::op::CreateConnection || s.opcode == hci::op::AuthenticationRequested)) {
            settle(s.opcode, now);
            finishPairing(s.opcode != hci::op::CreateConnection ? -EACCES : s.status == 0x0B ? -EBUSY : -EHOSTDOWN);
            return;
        }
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
        if (calling_) return;                          // (when it's over)
        if (pairing_ && !pairing_->connect_sent && !pairing_->handle) { sendConnect(now); return; }
        if (name_in_flight_ || discovering_ || !powered_ || !present_ || pairing_) return;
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

    // ── Connections and pairing ─────────────────────────────────────────────
    struct Pairing {
        hci::BdAddr addr;
        int64_t deadline = 0;
        std::optional<uint16_t> handle;
        bool connect_sent = false;
        int tries = 0;
        int64_t retry_at = 0;
    };

    void sendConnect(int64_t now) {
        if (!pairing_) return;
        const auto it = devices_.find(pairing_->addr);
        if (it == devices_.end()) return;
        pairing_->connect_sent = true;
        ++pairing_->tries;
        enqueueConnect(it->second);
        pump(now);
    }
    void enqueueConnect(const Device& d) {
        enqueue(hci::createConnection(d.addr, d.page_scan_rep_mode,
                                      d.clock_offset ? static_cast<uint16_t>(d.clock_offset | 0x8000) : 0));
    }
    // (Over when the controller says so, as a connection that wasn't made.)
    void stopCalling() { if (calling_) enqueue(hci::createConnectionCancel(*calling_)); }

    bool namesWaiting() const {
        return !pairing_ && !name_in_flight_ && !calling_ && !discovering_ && powered_ && present_ && !names_todo_.empty();
    }

    bool pairingWith(const hci::BdAddr& a) const { return pairing_ && pairing_->addr == a; }
    void deviceChanged(const Device& d) { if (cb_.device_changed) cb_.device_changed(d); }

    void finishPairing(int32_t result) {
        if (!pairing_) return;
        const hci::BdAddr a = pairing_->addr;
        pairing_.reset();
        if (auto it = devices_.find(a); it != devices_.end()) {
            if (result == 0) it->second.paired = true;
            deviceChanged(it->second);
        }
        if (cb_.pairing_done) cb_.pairing_done(a, result);
    }

    void onConnected(const hci::ConnectionComplete& c, int64_t now) {
        if (c.link_type != 0x01) return;                       // ACL only (not SCO)
        const bool asked = pairingWith(c.addr), called = calling_ == c.addr;
        if (called) {
            calling_.reset();
            if (c.status != 0) { nextName(now); return; }      // (not there, or put off for something asked for)
        }
        if (c.status == 0x0B && asked) {
            // A link to it is there already, or coming: earbuds connect to us by
            // themselves, as when the adapter comes back. Go on with that one:
            // now if it's up, else when its own Connection Complete comes (the
            // pairing's timeout if it never does).
            if (const auto it = devices_.find(c.addr); it != devices_.end() && it->second.handle) {
                pairing_->handle = *it->second.handle;
                enqueue(hci::authenticationRequested(*it->second.handle));
                pump(now);
            }
            return;
        }
        if (c.status != 0) {
            if (asked) finishPairing(c.status == 0x04 ? -EHOSTDOWN : -ECONNREFUSED);   // 0x04: page timeout
            return;
        }
        Device& d = devices_[c.addr];
        d.addr = c.addr;
        d.connected = true;
        d.encrypted = false;
        d.ours = asked || called;
        d.handle = c.handle;
        securing_.erase(c.handle);
        deviceChanged(d);
        if (asked) {
            pairing_->handle = c.handle;
            enqueue(hci::authenticationRequested(c.handle));
            pump(now);
        } else if (called) {
            secure(c.addr, now);
            nextName(now);
        }
    }

    void onDisconnected(const hci::HandleStatus& h) {
        if (h.status != 0) return;
        for (auto& [a, d] : devices_)
            if (d.handle == h.handle) {
                d.handle.reset();
                d.gone_why = h.reason;
                d.connected = d.encrypted = d.ours = false;
                securing_.erase(h.handle);
                deviceChanged(d);
                if (cb_.link_changed) cb_.link_changed(d);
                if (pairing_ && pairing_->handle == h.handle) finishPairing(-ECONNRESET);
                return;
            }
    }

    void onAuthenticated(const hci::HandleStatus& h, int64_t now) {
        if (securing_.erase(h.handle) && !(pairing_ && pairing_->handle == h.handle)) {
            enqueue(h.status == 0 ? hci::setConnectionEncryption(h.handle, true) : hci::disconnect(h.handle));
            pump(now);
            return;
        }
        if (!pairing_ || pairing_->handle != h.handle) return;
        const auto it = devices_.find(pairing_->addr);
        if (h.status == 0x06 && it != devices_.end() && it->second.link_key) {
            // "PIN or Key Missing": the device has forgotten us (paired with
            // something else since). The key is no use: dropped, and the device
            // shown as not paired, so pairing it again is what's offered.
            it->second.link_key.reset();
            it->second.key_type = 0;
            it->second.paired = false;
        }
        if (h.status != 0 || it == devices_.end() || !it->second.link_key) {
            finishPairing(-EACCES);
            return;
        }
        it->second.ours = true;
        enqueue(hci::setConnectionEncryption(h.handle, true));
        pump(now);
        finishPairing(0);
    }

    void onEncryption(const hci::EncryptionChange& c) {
        for (auto& [a, d] : devices_)
            if (d.handle == c.handle) {
                d.encrypted = c.status == 0 && c.on;
                if (cb_.link_changed) cb_.link_changed(d);
                return;
            }
    }

    void onLinkKey(const hci::LinkKeyNote& k) {
        // Only for a device being paired, or one paired before (a key changed on the
        // link): never a key from a pairing nobody asked for.
        const auto it = devices_.find(k.addr);
        if (it == devices_.end() || !(pairingWith(k.addr) || it->second.paired)) return;
        it->second.link_key = k.key;
        it->second.key_type = k.type;
        if (it->second.paired) deviceChanged(it->second);     // (its new key to keep)
    }

    // (Class: peripheral, with keys.)
    [[nodiscard]] static bool hasKeys(const Device& d) { return (d.cod >> 8 & 0x1f) == 0x05 && (d.cod & 0x40); }

    void tellCode(const hci::BdAddr& a, const std::string& code, int64_t now) {
        pairing_->deadline = now + kTypeTimeoutMs;
        if (cb_.pairing_code) cb_.pairing_code(a, code);
    }

    void onPairingQuestion(uint8_t code, const hci::BdAddr& a, std::span<const uint8_t> params, int64_t now) {
        const bool asked = pairingWith(a);
        const auto it = devices_.find(a);
        switch (code) {
        case hci::ev::LinkKeyRequest:
            if (it != devices_.end() && it->second.link_key) enqueue(hci::linkKeyRequestReply(a, *it->second.link_key));
            else enqueue(hci::linkKeyRequestNegativeReply(a));
            break;
        case hci::ev::PinCodeRequest:
            // One with no keys has 0000 built in; on a keyboard, what we say is typed.
            if (asked && it != devices_.end() && hasKeys(it->second)) {
                std::string code;
                for (int i = 0; i < 6; ++i) code += static_cast<char>('0' + ::arc4random_uniform(10));
                enqueue(hci::pinCodeRequestReply(a, code));
                tellCode(a, code, now);
            } else if (asked) enqueue(hci::pinCodeRequestReply(a, "0000"));
            else enqueue(hci::pinCodeRequestNegativeReply(a));
            break;
        case hci::ev::IoCapabilityRequest:
            // Dedicated bonding. To a keyboard, we've a screen: the code typed on it proves that
            // nobody is in between. To the rest, no input or output.
            if (asked && it != devices_.end() && hasKeys(it->second)) enqueue(hci::ioCapabilityRequestReply(a, 0x00, 0x03));
            else if (asked) enqueue(hci::ioCapabilityRequestReply(a, 0x03, 0x02));
            else enqueue(hci::ioCapabilityRequestNegativeReply(a));
            break;
        case hci::ev::UserConfirmationRequest:
            if (asked) enqueue(hci::userConfirmationRequestReply(a));          // Just Works
            else enqueue(hci::userConfirmationRequestNegativeReply(a));
            break;
        case hci::ev::UserPasskeyRequest:
            enqueue(hci::userPasskeyRequestNegativeReply(a));                  // (we said we've no keys)
            break;
        case hci::ev::UserPasskeyNotification:
            if (const auto n = hci::parsePasskey({code, params}); asked && n) {
                const std::string digits = std::to_string(*n);
                tellCode(a, std::string(6 - digits.size(), '0') + digits, now);
            }
            return;                                                            // (it isn't a question)
        case hci::ev::SimplePairingComplete:
            if (asked && !params.empty() && params[0] != 0) finishPairing(-EACCES);
            return;
        default:
            return;
        }
        pump(now);
    }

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
    std::optional<hci::BdAddr> calling_;         // by call(): not asked for by the user
    int64_t call_deadline_ = 0;
    std::map<hci::BdAddr, Device> devices_;
    std::optional<Pairing> pairing_;
    std::set<uint16_t> securing_;               // links asked to prove their key, by secure()
    std::vector<hci::BdAddr> rejoin_;           // linked when it was turned off
};

// ── Device database ─────────────────────────────────────────────────────────
// Paired devices, one per line: "AA:BB:CC:DD:EE:FF<TAB>cod-hex<TAB>name<TAB>key", the
// key 32 hex digits (as the controller gave it), ":" and its type. (Lines from before
// pairing have no key.) The file is root's, mode 0600: the keys are the pairing.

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
        if (t2 != std::string_view::npos) {
            const size_t t3 = line.find('\t', t2 + 1);
            d.name = std::string(line.substr(t2 + 1, (t3 == std::string_view::npos ? line.size() : t3) - t2 - 1));
            if (t3 != std::string_view::npos) {
                const std::string_view k = line.substr(t3 + 1);
                hci::LinkKey key{};
                bool ok = k.size() >= 32;
                for (size_t i = 0; ok && i < 32; ++i) {
                    const char c = k[i];
                    const int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                                : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                    if (v < 0) ok = false;
                    else key[i / 2] = static_cast<uint8_t>(key[i / 2] * 16 + v);
                }
                if (ok) {
                    d.link_key = key;
                    if (k.size() > 33 && k[32] == ':') d.key_type = static_cast<uint8_t>(std::atoi(std::string(k.substr(33)).c_str()));
                }
            }
        }
        d.paired = true;
        out.push_back(std::move(d));
    }
    return out;
}

inline std::string formatDeviceDb(const std::map<hci::BdAddr, Device>& devices) {
    std::string out = "# xblued paired devices: address, class of device, name, link key:type\n";
    for (const auto& [a, d] : devices) {
        if (!d.paired) continue;
        char cod[16];
        std::snprintf(cod, sizeof(cod), "%06x", d.cod & 0xFFFFFF);
        std::string name;
        for (char c : d.name) name += (c == '\n' || c == '\t') ? ' ' : c;
        out += a.str() + "\t" + cod + "\t" + name;
        if (d.link_key) {
            char key[40];
            for (size_t i = 0; i < 16; ++i) std::snprintf(key + 2 * i, 3, "%02x", (*d.link_key)[i]);
            out += "\t" + std::string(key, 32) + ":" + std::to_string(d.key_type);
        }
        out += "\n";
    }
    return out;
}

}  // namespace fbx::xserver::xblued
