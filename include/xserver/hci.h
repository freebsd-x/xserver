#pragma once

// Bluetooth HCI packets for xblued: building commands and reading events.
// Pure code — no sockets, no system calls — so the unit tests cover it and
// the daemon only moves bytes. Layouts are from the Bluetooth Core spec
// (vol 4 part E). On FreeBSD a raw HCI socket carries whole packets including
// the one-byte packet type (0x01 command, 0x04 event), so these do too.

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::hci {

inline constexpr uint8_t kCommandPkt = 0x01;
inline constexpr uint8_t kEventPkt   = 0x04;

// A device address as it travels on the wire: least significant byte first.
struct BdAddr {
    std::array<uint8_t, 6> b{};
    friend bool operator==(const BdAddr&, const BdAddr&) = default;
    friend auto operator<=>(const BdAddr&, const BdAddr&) = default;

    // "AA:BB:CC:DD:EE:FF", most significant byte first (how people write it).
    [[nodiscard]] std::string str() const {
        char s[18];
        std::snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X",
                      b[5], b[4], b[3], b[2], b[1], b[0]);
        return s;
    }
    static std::optional<BdAddr> parse(std::string_view s) noexcept {
        if (s.size() != 17) return std::nullopt;
        BdAddr a;
        for (int i = 0; i < 6; ++i) {
            if (i > 0 && s[i * 3 - 1] != ':') return std::nullopt;
            int v = 0;
            for (int k = 0; k < 2; ++k) {
                char c = s[i * 3 + k];
                int d = (c >= '0' && c <= '9') ? c - '0'
                      : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                      : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                if (d < 0) return std::nullopt;
                v = v * 16 + d;
            }
            a.b[5 - i] = static_cast<uint8_t>(v);
        }
        return a;
    }
};

constexpr uint16_t opcode(uint16_t ogf, uint16_t ocf) noexcept {
    return static_cast<uint16_t>((ogf << 10) | (ocf & 0x03FF));
}

// Commands xblued sends.
namespace op {
inline constexpr uint16_t Inquiry             = opcode(0x01, 0x0001);
inline constexpr uint16_t InquiryCancel       = opcode(0x01, 0x0002);
inline constexpr uint16_t RemoteNameRequest   = opcode(0x01, 0x0019);
inline constexpr uint16_t Reset               = opcode(0x03, 0x0003);
inline constexpr uint16_t WriteLocalName      = opcode(0x03, 0x0013);
inline constexpr uint16_t WriteScanEnable     = opcode(0x03, 0x001A);
inline constexpr uint16_t WriteClassOfDevice  = opcode(0x03, 0x0024);
inline constexpr uint16_t WriteInquiryMode    = opcode(0x03, 0x0045);
inline constexpr uint16_t ReadBdAddr          = opcode(0x04, 0x0009);
}  // namespace op

// Events xblued reads.
namespace ev {
inline constexpr uint8_t InquiryComplete           = 0x01;
inline constexpr uint8_t InquiryResult             = 0x02;
inline constexpr uint8_t RemoteNameRequestComplete = 0x07;
inline constexpr uint8_t CommandComplete           = 0x0E;
inline constexpr uint8_t CommandStatus             = 0x0F;
inline constexpr uint8_t InquiryResultWithRssi     = 0x22;
inline constexpr uint8_t ExtendedInquiryResult     = 0x2F;
}  // namespace ev

using Packet = std::vector<uint8_t>;

inline Packet command(uint16_t opc, std::span<const uint8_t> params = {}) {
    Packet p;
    p.reserve(4 + params.size());
    p.push_back(kCommandPkt);
    p.push_back(static_cast<uint8_t>(opc & 0xFF));
    p.push_back(static_cast<uint8_t>(opc >> 8));
    p.push_back(static_cast<uint8_t>(params.size()));
    p.insert(p.end(), params.begin(), params.end());
    return p;
}

// ── Command builders ─────────────────────────────────────────────────────────

inline Packet reset() { return command(op::Reset); }
inline Packet readBdAddr() { return command(op::ReadBdAddr); }

// 0 = no scans, 1 = inquiry scan (discoverable), 2 = page scan (connectable),
// 3 = both.
inline Packet writeScanEnable(uint8_t scan) {
    const uint8_t p[] = {scan};
    return command(op::WriteScanEnable, p);
}

// 2 = inquiry results with RSSI or extended (names come in the result).
inline Packet writeInquiryMode(uint8_t mode) {
    const uint8_t p[] = {mode};
    return command(op::WriteInquiryMode, p);
}

inline Packet writeClassOfDevice(uint32_t cod) {
    const uint8_t p[] = {static_cast<uint8_t>(cod), static_cast<uint8_t>(cod >> 8),
                         static_cast<uint8_t>(cod >> 16)};
    return command(op::WriteClassOfDevice, p);
}

inline Packet writeLocalName(std::string_view name) {
    std::array<uint8_t, 248> p{};   // UTF-8, zero padded
    for (size_t i = 0; i < name.size() && i < p.size() - 1; ++i) p[i] = static_cast<uint8_t>(name[i]);
    return command(op::WriteLocalName, p);
}

// General inquiry (GIAC 0x9E8B33). length in units of 1.28 s (1..0x30).
inline Packet inquiry(uint8_t length_units, uint8_t max_responses = 0) {
    const uint8_t p[] = {0x33, 0x8B, 0x9E, length_units, max_responses};
    return command(op::Inquiry, p);
}
inline Packet inquiryCancel() { return command(op::InquiryCancel); }

inline Packet remoteNameRequest(const BdAddr& a, uint8_t page_scan_rep_mode, uint16_t clock_offset) {
    std::array<uint8_t, 10> p{};
    for (int i = 0; i < 6; ++i) p[i] = a.b[i];
    p[6] = page_scan_rep_mode;
    p[7] = 0;                                     // reserved
    // Bit 15 says the clock offset is valid; pass it through as received.
    p[8] = static_cast<uint8_t>(clock_offset);
    p[9] = static_cast<uint8_t>(clock_offset >> 8);
    return command(op::RemoteNameRequest, p);
}

// ── Events ───────────────────────────────────────────────────────────────────

// An event split into code and parameters. nullopt for anything that isn't a
// well-formed event packet (wrong type, short, length mismatch).
struct Event {
    uint8_t code = 0;
    std::span<const uint8_t> params;
};
inline std::optional<Event> parseEvent(std::span<const uint8_t> pkt) noexcept {
    if (pkt.size() < 3 || pkt[0] != kEventPkt) return std::nullopt;
    const size_t len = pkt[2];
    if (pkt.size() != 3 + len) return std::nullopt;
    return Event{pkt[1], pkt.subspan(3, len)};
}

struct CommandComplete {
    uint16_t opcode = 0;
    uint8_t  status = 0xFF;                   // first return parameter (all ours have one)
    std::span<const uint8_t> ret;             // return parameters after the status
};
inline std::optional<CommandComplete> parseCommandComplete(const Event& e) noexcept {
    if (e.code != ev::CommandComplete || e.params.size() < 3) return std::nullopt;
    CommandComplete c;
    c.opcode = static_cast<uint16_t>(e.params[1] | (e.params[2] << 8));
    if (e.params.size() >= 4) {
        c.status = e.params[3];
        c.ret = e.params.subspan(4);
    }
    return c;
}

struct CommandStatus {
    uint8_t  status = 0xFF;
    uint16_t opcode = 0;
};
inline std::optional<CommandStatus> parseCommandStatus(const Event& e) noexcept {
    if (e.code != ev::CommandStatus || e.params.size() < 4) return std::nullopt;
    return CommandStatus{e.params[0], static_cast<uint16_t>(e.params[2] | (e.params[3] << 8))};
}

// One device seen during an inquiry, from any of the three inquiry result events.
struct InquiryHit {
    BdAddr   addr;
    uint8_t  page_scan_rep_mode = 0;
    uint32_t cod = 0;                          // class of device (24 bits)
    uint16_t clock_offset = 0;
    std::optional<int8_t> rssi;                // dBm, when the event carries it
    std::string name;                          // from EIR, when the event carries it
};

inline BdAddr readAddr(std::span<const uint8_t> p) noexcept {
    BdAddr a;
    for (int i = 0; i < 6; ++i) a.b[i] = p[i];
    return a;
}

// Name from Extended Inquiry Response data: complete (0x09) preferred over
// shortened (0x08). Stops at the first zero-length entry or malformed one.
inline std::string eirName(std::span<const uint8_t> eir) {
    std::string shortened;
    size_t i = 0;
    while (i < eir.size()) {
        const size_t len = eir[i];
        if (len == 0 || i + 1 + len > eir.size()) break;
        const uint8_t type = eir[i + 1];
        std::string_view data(reinterpret_cast<const char*>(eir.data() + i + 2), len - 1);
        if (type == 0x09) return std::string(data);
        if (type == 0x08 && shortened.empty()) shortened = std::string(data);
        i += 1 + len;
    }
    return shortened;
}

// Results are read as consecutive records (as controllers send them and as
// other stacks parse them; with one response per event — the norm — that's
// also the spec's field-array layout).
inline std::vector<InquiryHit> parseInquiryResults(const Event& e) {
    std::vector<InquiryHit> out;
    if (e.params.empty()) return out;
    const size_t n = e.params[0];
    auto p = e.params.subspan(1);
    if (e.code == ev::InquiryResult) {
        // bdaddr 6, psrm 1, reserved 2, cod 3, clock 2 = 14
        if (p.size() < n * 14) return out;
        for (size_t k = 0; k < n; ++k) {
            auto r = p.subspan(k * 14, 14);
            InquiryHit h;
            h.addr = readAddr(r);
            h.page_scan_rep_mode = r[6];
            h.cod = static_cast<uint32_t>(r[9] | (r[10] << 8) | (r[11] << 16));
            h.clock_offset = static_cast<uint16_t>(r[12] | (r[13] << 8));
            out.push_back(std::move(h));
        }
    } else if (e.code == ev::InquiryResultWithRssi) {
        // bdaddr 6, psrm 1, reserved 1, cod 3, clock 2, rssi 1 = 14
        if (p.size() < n * 14) return out;
        for (size_t k = 0; k < n; ++k) {
            auto r = p.subspan(k * 14, 14);
            InquiryHit h;
            h.addr = readAddr(r);
            h.page_scan_rep_mode = r[6];
            h.cod = static_cast<uint32_t>(r[8] | (r[9] << 8) | (r[10] << 16));
            h.clock_offset = static_cast<uint16_t>(r[11] | (r[12] << 8));
            h.rssi = static_cast<int8_t>(r[13]);
            out.push_back(std::move(h));
        }
    } else if (e.code == ev::ExtendedInquiryResult) {
        // always one: bdaddr 6, psrm 1, reserved 1, cod 3, clock 2, rssi 1, eir 240
        if (n != 1 || p.size() < 14) return out;
        InquiryHit h;
        h.addr = readAddr(p);
        h.page_scan_rep_mode = p[6];
        h.cod = static_cast<uint32_t>(p[8] | (p[9] << 8) | (p[10] << 16));
        h.clock_offset = static_cast<uint16_t>(p[11] | (p[12] << 8));
        h.rssi = static_cast<int8_t>(p[13]);
        h.name = eirName(p.subspan(14));
        out.push_back(std::move(h));
    }
    return out;
}

struct RemoteName {
    uint8_t status = 0xFF;
    BdAddr addr;
    std::string name;
};
inline std::optional<RemoteName> parseRemoteName(const Event& e) {
    if (e.code != ev::RemoteNameRequestComplete || e.params.size() < 7) return std::nullopt;
    RemoteName r;
    r.status = e.params[0];
    r.addr = readAddr(e.params.subspan(1));
    auto name = e.params.subspan(7);
    size_t len = 0;
    while (len < name.size() && name[len] != 0) ++len;
    r.name.assign(reinterpret_cast<const char*>(name.data()), len);
    return r;
}

// A short word for what kind of device a class of device describes, for the
// UI's icon: "keyboard", "mouse", "headset", "phone", "computer", ... or "".
inline const char* deviceKind(uint32_t cod) noexcept {
    const uint32_t major = (cod >> 8) & 0x1F;
    const uint32_t minor = (cod >> 2) & 0x3F;
    switch (major) {
    case 0x01: return "computer";
    case 0x02: return "phone";
    case 0x04: return (minor == 0x01 || minor == 0x02) ? "headset" : "audio";
    case 0x05: {
        const uint32_t kb_mouse = (minor >> 4) & 0x3;   // 01 keyboard, 10 pointer, 11 combo
        if (kb_mouse == 0x1 || kb_mouse == 0x3) return "keyboard";
        if (kb_mouse == 0x2) return "mouse";
        return ((minor & 0x0F) == 0x02) ? "gamepad" : "input";
    }
    case 0x06: return "printer";
    default:   return "";
    }
}

}  // namespace fbx::xserver::hci
