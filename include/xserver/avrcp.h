#pragma once

// The source's side of AVRCP over AVCTP, for a headset's volume: pure, a packet
// in, the packets to send back out; the L2CAP control channel (PSM 0x17) is the
// caller's. From the AVRCP 1.6 and AVCTP 1.4 specifications.
//
// Two ways a headset's volume comes to us, and we take either:
//  - Absolute volume (AVRCP 1.4 and later, the headset a "category 2" target):
//    we ask which events it has (GetCapabilities); if the volume is one, we
//    keep a notification registered (RegisterNotification, EVENT_VOLUME_CHANGED)
//    and set it ourselves (SetAbsoluteVolume). The headset turns the sound down
//    itself then, so ours goes to it at full level: only once it has accepted a
//    volume of ours, never on its word alone (full level to one that ignored us
//    would be loud).
//  - Its buttons as remote control keys (PASS THROUGH: volume up and down, play,
//    pause …) sent to us as the target: ours to act on.
// Anything else asked of us (it browsing our player, say) is answered "not
// implemented", which every controller has to take.

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace fbx::xserver::avrcp {

inline constexpr uint16_t kPsm = 0x0017;          // the AVCTP control channel
inline constexpr uint16_t kProfile = 0x110E;      // A/V remote control (AVCTP's PID)

// AV/C command types and responses.
inline constexpr uint8_t kControl = 0x0, kStatus = 0x1, kNotify = 0x3;
inline constexpr uint8_t kNotImplemented = 0x8, kAccepted = 0x9, kRejected = 0xA,
                         kStable = 0xC, kChanged = 0xD, kInterim = 0xF;
inline constexpr uint8_t kPanel = 0x48;           // subunit: panel (9 << 3), id 0
inline constexpr uint8_t kVendorDependent = 0x00, kUnitInfo = 0x30, kSubunitInfo = 0x31,
                         kPassThrough = 0x7C;
// Vendor dependent PDUs (company: the Bluetooth SIG).
inline constexpr uint8_t kGetCapabilities = 0x10, kRegisterNotification = 0x31,
                         kSetAbsoluteVolume = 0x50;
inline constexpr uint8_t kEventsSupported = 0x03;
inline constexpr uint8_t kEventVolumeChanged = 0x0D;
// PASS THROUGH operations.
inline constexpr uint8_t kOpVolumeUp = 0x41, kOpVolumeDown = 0x42, kOpMute = 0x43,
                         kOpPlay = 0x44, kOpStop = 0x45, kOpPause = 0x46,
                         kOpForward = 0x4B, kOpBackward = 0x4C;

// 0-100 (ours) and 0-127 (AVRCP's), rounded.
[[nodiscard]] inline int toAvrcp(int percent) {
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    return (percent * 127 + 50) / 100;
}
[[nodiscard]] inline int toPercent(int volume) {
    volume = volume < 0 ? 0 : volume > 127 ? 127 : volume;
    return (volume * 100 + 63) / 127;
}

// What a key of its asks of the player, as MediaPlayerService has it: 0 play or pause, 1 stop,
// 2 next, 3 previous, 4 pause; -1: nothing of the player's. (It isn't told whether something
// plays, so "play" is also what one with a single button says to pause.)
[[nodiscard]] constexpr int playerKey(int op) noexcept {
    switch (op) {
        case kOpPlay:     return 0;
        case kOpStop:     return 1;
        case kOpForward:  return 2;
        case kOpBackward: return 3;
        case kOpPause:    return 4;
        default:          return -1;
    }
}

struct Event {
    enum Kind {
        AbsoluteVolume,   // value 1: it took our volume and sets its own from now; 0: it doesn't
        Volume,           // its volume changed there (its buttons): value 0-100
        Key,              // a key pressed on it: value a kOp*
    } kind;
    int value = 0;
};

using Packet = std::vector<uint8_t>;

class Remote {
public:
    // To send once the channel is open: which events it has.
    [[nodiscard]] Packet start() {
        return vendor(kStatus, kGetCapabilities, {kEventsSupported});
    }

    // One packet from it; returns what to send back.
    std::vector<Packet> feed(std::span<const uint8_t> p) {
        std::vector<Packet> out;
        if (p.size() < 6) return out;
        const uint8_t label = p[0] >> 4;
        const bool single = ((p[0] >> 2) & 3) == 0;
        const bool response = (p[0] & 2) != 0;
        const bool bad_pid = (p[0] & 1) != 0;
        if (!single) return out;                        // (fragmented: nothing we use comes so)
        if (((p[1] << 8) | p[2]) != kProfile) {
            if (!response) out.push_back(invalidProfile(p));
            return out;
        }
        if (bad_pid) return out;
        const auto av = p.subspan(3);
        if (response) answer(av, out);
        else command(label, av, out);
        return out;
    }

    // Our volume, 0-100, kept, and sent to it when it can take one (else nothing:
    // the sound is turned down here). Set it before its capabilities come: it's
    // the first volume it's sent.
    std::vector<Packet> setVolume(int percent) {
        wanted_ = percent;
        if (!capable_) return {};
        // Its own change, come back to it from ours: not sent (its 128 steps are
        // more than our 101, so it might be a step off and go round again).
        if (percent == said_) return {};
        said_ = -1;
        const int v = toAvrcp(percent);
        if (absolute_ && v == volume_) return {};
        return {setAbsolute(v)};
    }

    std::vector<Event> takeEvents() { return std::exchange(events_, {}); }
    [[nodiscard]] bool absoluteVolume() const { return absolute_; }
    [[nodiscard]] bool knowsAbsoluteVolume() const { return asked_; }

private:
    // ── Ours to send ────────────────────────────────────────────────────────
    Packet header(uint8_t label, bool response) const {
        return {static_cast<uint8_t>(label << 4 | (response ? 2 : 0)),
                static_cast<uint8_t>(kProfile >> 8), static_cast<uint8_t>(kProfile & 0xFF)};
    }
    Packet vendor(uint8_t ctype, uint8_t pdu, std::vector<uint8_t> params) {
        Packet p = header(label_, false);
        label_ = (label_ + 1) & 0xF;
        p.insert(p.end(), {ctype, kPanel, kVendorDependent, 0x00, 0x19, 0x58, pdu, 0x00,
                           static_cast<uint8_t>(params.size() >> 8), static_cast<uint8_t>(params.size() & 0xFF)});
        p.insert(p.end(), params.begin(), params.end());
        return p;
    }
    Packet setAbsolute(int v) {
        volume_ = v;
        return vendor(kControl, kSetAbsoluteVolume, {static_cast<uint8_t>(v)});
    }
    void noAbsoluteVolume() {
        const bool was = capable_ || absolute_;
        capable_ = absolute_ = false;
        if (was) say(Event::AbsoluteVolume, 0);
    }
    Packet registerVolume() {
        return vendor(kNotify, kRegisterNotification, {kEventVolumeChanged, 0, 0, 0, 0});
    }
    // A command for another profile: back with "invalid PID" and nothing more.
    static Packet invalidProfile(std::span<const uint8_t> p) {
        return {static_cast<uint8_t>((p[0] & 0xF0) | 2 | 1), p[1], p[2]};
    }
    // Its command back, with our response in its type's place.
    Packet reply(uint8_t label, std::span<const uint8_t> av, uint8_t response) const {
        Packet p = header(label, true);
        p.insert(p.end(), av.begin(), av.end());
        p[3] = response;
        return p;
    }

    void say(Event::Kind k, int v) { events_.push_back({k, v}); }

    // ── A command from it (we're its target) ────────────────────────────────
    void command(uint8_t label, std::span<const uint8_t> av, std::vector<Packet>& out) {
        if (av.size() < 3) return;
        const uint8_t opcode = av[2];
        if (opcode == kPassThrough && av.size() >= 5) {
            const bool released = (av[3] & 0x80) != 0;
            const uint8_t op = av[3] & 0x7F;
            if (!released) say(Event::Key, op);
            out.push_back(reply(label, av, kAccepted));
            return;
        }
        if ((opcode == kUnitInfo || opcode == kSubunitInfo) && av[0] == kStatus) {
            Packet p = header(label, true);
            p.insert(p.end(), {kStable, 0xFF, opcode, 0x07, kPanel, 0xFF, 0xFF, 0xFF});
            out.push_back(p);
            return;
        }
        out.push_back(reply(label, av, kNotImplemented));
    }

    // ── A response from it (to our commands) ────────────────────────────────
    void answer(std::span<const uint8_t> av, std::vector<Packet>& out) {
        if (av.size() < 3 || av[2] != kVendorDependent) return;
        const uint8_t response = av[0] & 0x0F;
        if (av.size() < 10 || av[3] != 0x00 || av[4] != 0x19 || av[5] != 0x58) return;
        const uint8_t pdu = av[6];
        const size_t len = static_cast<size_t>(av[8] << 8 | av[9]);
        const auto params = av.subspan(10);
        if (params.size() < len) return;
        switch (pdu) {
        case kGetCapabilities: {
            if (asked_) return;
            asked_ = true;
            bool volume = false;
            if (response == kStable && len >= 2 && params[0] == kEventsSupported)
                for (size_t i = 0; i < params[1] && 2 + i < len; ++i)
                    if (params[2 + i] == kEventVolumeChanged) volume = true;
            if (!volume) { say(Event::AbsoluteVolume, 0); return; }
            capable_ = true;
            out.push_back(registerVolume());
            if (wanted_ >= 0) out.push_back(setAbsolute(toAvrcp(wanted_)));
            return;
        }
        case kRegisterNotification:
            if (len < 2 || params[0] != kEventVolumeChanged) return;
            if (response == kInterim || response == kChanged) {
                const int v = params[1] & 0x7F;
                // (Before it took ours, its own volume isn't ours to follow.)
                if (absolute_ && v != volume_) {
                    volume_ = v;
                    said_ = toPercent(v);
                    say(Event::Volume, said_);
                }
                // Told once: asked again for the next change.
                if (response == kChanged) out.push_back(registerVolume());
            } else if (response == kRejected || response == kNotImplemented) {
                noAbsoluteVolume();
            }
            return;
        case kSetAbsoluteVolume:
            if (response == kAccepted && len >= 1) {
                // What it set may differ from what we asked (its steps): that's its volume now.
                volume_ = params[0] & 0x7F;
                if (capable_ && !absolute_) {
                    absolute_ = true;
                    say(Event::AbsoluteVolume, 1);
                }
            } else if (response == kRejected || response == kNotImplemented) {
                noAbsoluteVolume();
            }
            return;
        default:
            return;
        }
    }

    uint8_t label_ = 0;
    bool asked_ = false;        // its capabilities answered
    bool capable_ = false;      // it has the volume event: ours may be sent
    bool absolute_ = false;     // and it took one: it sets its own
    int wanted_ = -1;           // our volume, 0-100
    int volume_ = -1;           // its volume as last known, 0-127
    int said_ = -1;             // that, as we were told it (0-100)
    std::vector<Event> events_;
};

}  // namespace fbx::xserver::avrcp
