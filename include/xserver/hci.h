#pragma once

// Bluetooth HCI packets for xblued: building commands and reading events.
// Pure code — no sockets, no system calls — so the unit tests cover it and
// the daemon only moves bytes. Layouts are from the Bluetooth Core spec
// (vol 4 part E). On FreeBSD a raw HCI socket carries whole packets including
// the one-byte packet type (0x01 command, 0x04 event), so these do too.

#include <algorithm>
#include <array>
#include <initializer_list>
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
inline constexpr uint16_t ReadLocalFeatures   = opcode(0x04, 0x0003);
inline constexpr uint16_t ReadBufferSize      = opcode(0x04, 0x0005);
// Connections and pairing (Core spec vol 4 part E §7.1, §7.3). Not in FreeBSD's
// ng_hci.h for the Secure Simple Pairing ones.
inline constexpr uint16_t CreateConnection             = opcode(0x01, 0x0005);
inline constexpr uint16_t Disconnect                   = opcode(0x01, 0x0006);
inline constexpr uint16_t CreateConnectionCancel       = opcode(0x01, 0x0008);
inline constexpr uint16_t LinkKeyRequestReply          = opcode(0x01, 0x000B);
inline constexpr uint16_t LinkKeyRequestNegativeReply  = opcode(0x01, 0x000C);
inline constexpr uint16_t PinCodeRequestReply          = opcode(0x01, 0x000D);
inline constexpr uint16_t PinCodeRequestNegativeReply  = opcode(0x01, 0x000E);
inline constexpr uint16_t AuthenticationRequested      = opcode(0x01, 0x0011);
inline constexpr uint16_t SetConnectionEncryption      = opcode(0x01, 0x0013);
inline constexpr uint16_t IoCapabilityRequestReply     = opcode(0x01, 0x002B);
inline constexpr uint16_t UserConfirmationRequestReply = opcode(0x01, 0x002C);
inline constexpr uint16_t UserConfirmationRequestNegativeReply = opcode(0x01, 0x002D);
inline constexpr uint16_t UserPasskeyRequestNegativeReply = opcode(0x01, 0x002F);
inline constexpr uint16_t IoCapabilityRequestNegativeReply = opcode(0x01, 0x0034);
inline constexpr uint16_t SetEventMask                 = opcode(0x03, 0x0001);
inline constexpr uint16_t WriteSimplePairingMode       = opcode(0x03, 0x0056);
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
inline constexpr uint8_t ConnectionComplete        = 0x03;
inline constexpr uint8_t DisconnectionComplete     = 0x05;
inline constexpr uint8_t AuthenticationComplete    = 0x06;
inline constexpr uint8_t EncryptionChange          = 0x08;
inline constexpr uint8_t PinCodeRequest            = 0x16;
inline constexpr uint8_t LinkKeyRequest            = 0x17;
inline constexpr uint8_t LinkKeyNotification       = 0x18;
inline constexpr uint8_t IoCapabilityRequest       = 0x31;
inline constexpr uint8_t UserConfirmationRequest   = 0x33;
inline constexpr uint8_t UserPasskeyRequest        = 0x34;
inline constexpr uint8_t SimplePairingComplete     = 0x36;
inline constexpr uint8_t UserPasskeyNotification   = 0x3B;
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
inline Packet readLocalFeatures() { return command(op::ReadLocalFeatures); }
inline Packet readBufferSize() { return command(op::ReadBufferSize); }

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

// ── Connections and pairing ──────────────────────────────────────────────────

using LinkKey = std::array<uint8_t, 16>;

namespace detail {
inline Packet withAddr(uint16_t opc, const BdAddr& a, std::initializer_list<uint8_t> more = {}) {
    std::vector<uint8_t> p(a.b.begin(), a.b.end());
    p.insert(p.end(), more.begin(), more.end());
    return command(opc, p);
}
}  // namespace detail

// An ACL link to `a` (DM1/DH1/DM3/DH3/DM5/DH5; role switch allowed). Clock offset with
// bit 15 set if it's known (from an inquiry result).
inline Packet createConnection(const BdAddr& a, uint8_t page_scan_rep_mode, uint16_t clock_offset) {
    return detail::withAddr(op::CreateConnection, a, {0x18, 0xCC, page_scan_rep_mode, 0x00,
                            static_cast<uint8_t>(clock_offset), static_cast<uint8_t>(clock_offset >> 8), 0x01});
}
inline Packet createConnectionCancel(const BdAddr& a) { return detail::withAddr(op::CreateConnectionCancel, a, {}); }
inline Packet disconnect(uint16_t handle, uint8_t reason = 0x13) {   // 0x13: the user ended it
    const uint8_t p[] = {static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8), reason};
    return command(op::Disconnect, p);
}
inline Packet authenticationRequested(uint16_t handle) {
    const uint8_t p[] = {static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8)};
    return command(op::AuthenticationRequested, p);
}
inline Packet setConnectionEncryption(uint16_t handle, bool on) {
    const uint8_t p[] = {static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8), static_cast<uint8_t>(on)};
    return command(op::SetConnectionEncryption, p);
}
inline Packet linkKeyRequestReply(const BdAddr& a, const LinkKey& key) {
    std::vector<uint8_t> p(a.b.begin(), a.b.end());
    p.insert(p.end(), key.begin(), key.end());
    return command(op::LinkKeyRequestReply, p);
}
inline Packet linkKeyRequestNegativeReply(const BdAddr& a) { return detail::withAddr(op::LinkKeyRequestNegativeReply, a); }
// A legacy (pre-2.1) PIN, up to 16 bytes.
inline Packet pinCodeRequestReply(const BdAddr& a, std::string_view pin) {
    std::vector<uint8_t> p(a.b.begin(), a.b.end());
    const size_t n = std::min<size_t>(pin.size(), 16);
    p.push_back(static_cast<uint8_t>(n));
    for (size_t i = 0; i < 16; ++i) p.push_back(i < n ? static_cast<uint8_t>(pin[i]) : 0);
    return command(op::PinCodeRequestReply, p);
}
inline Packet pinCodeRequestNegativeReply(const BdAddr& a) { return detail::withAddr(op::PinCodeRequestNegativeReply, a); }
// io: 0 display only, 1 display yes/no, 2 keyboard only, 3 no input no output.
// auth: 0x02 dedicated bonding, 0x04 general bonding (+1: man-in-the-middle protection).
inline Packet ioCapabilityRequestReply(const BdAddr& a, uint8_t io, uint8_t auth) {
    return detail::withAddr(op::IoCapabilityRequestReply, a, {io, 0x00 /* no OOB data */, auth});
}
inline Packet ioCapabilityRequestNegativeReply(const BdAddr& a, uint8_t reason = 0x18) {   // 0x18: pairing not allowed
    return detail::withAddr(op::IoCapabilityRequestNegativeReply, a, {reason});
}
inline Packet userConfirmationRequestReply(const BdAddr& a) { return detail::withAddr(op::UserConfirmationRequestReply, a); }
inline Packet userConfirmationRequestNegativeReply(const BdAddr& a) { return detail::withAddr(op::UserConfirmationRequestNegativeReply, a); }
inline Packet userPasskeyRequestNegativeReply(const BdAddr& a) { return detail::withAddr(op::UserPasskeyRequestNegativeReply, a); }
inline Packet setEventMask(uint64_t mask) {
    uint8_t p[8];
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(mask >> (8 * i));
    return command(op::SetEventMask, p);
}
// The controller's default events (0x1FFFFFFFFFFF, all of them up to 0x2D: with
// Number Of Completed Packets, which ng_hci's ACL flow control counts on) and the 2.1
// ones it sends only when asked: extended inquiry results, encryption key refresh,
// the Secure Simple Pairing ones (IO capability request/response, user confirmation,
// passkey, OOB, pairing complete, passkey notification, keypress), link supervision
// timeout changed, remote host features.
inline constexpr uint64_t kEventMask = 0x1CBFDFFFFFFFFFFFull;
inline Packet writeSimplePairingMode(bool on) {
    const uint8_t p[] = {static_cast<uint8_t>(on)};
    return command(op::WriteSimplePairingMode, p);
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

// Connection / pairing events: what xblued needs of each. nullopt if it's short.
struct ConnectionComplete { uint8_t status; uint16_t handle; BdAddr addr; uint8_t link_type; };
inline std::optional<ConnectionComplete> parseConnectionComplete(const Event& e) {
    if (e.code != ev::ConnectionComplete || e.params.size() < 11) return std::nullopt;
    return ConnectionComplete{e.params[0], static_cast<uint16_t>((e.params[1] | (e.params[2] << 8)) & 0x0FFF),
                              readAddr(e.params.subspan(3)), e.params[9]};
}
struct EncryptionChange { uint8_t status; uint16_t handle; bool on; };
inline std::optional<EncryptionChange> parseEncryptionChange(const Event& e) {
    if (e.code != ev::EncryptionChange || e.params.size() < 4) return std::nullopt;
    return EncryptionChange{e.params[0], static_cast<uint16_t>((e.params[1] | (e.params[2] << 8)) & 0x0FFF), e.params[3] != 0};
}

struct HandleStatus { uint8_t status; uint16_t handle; uint8_t reason; };   // disconnection / authentication complete
inline std::optional<HandleStatus> parseHandleStatus(const Event& e) {
    if ((e.code != ev::DisconnectionComplete && e.code != ev::AuthenticationComplete) || e.params.size() < 3) return std::nullopt;
    return HandleStatus{e.params[0], static_cast<uint16_t>((e.params[1] | (e.params[2] << 8)) & 0x0FFF),
                        e.params.size() > 3 ? e.params[3] : uint8_t{0}};
}
// The address the event is about: PIN code / link key / IO capability / user
// confirmation / passkey requests (it's first), simple pairing complete (after the status).
inline std::optional<BdAddr> eventAddr(const Event& e) {
    const size_t at = e.code == ev::SimplePairingComplete ? 1 : 0;
    if (e.params.size() < at + 6) return std::nullopt;
    return readAddr(e.params.subspan(at));
}
// The six digits to type on a keyboard (it's told as a number: they start with zeros too).
inline std::optional<uint32_t> parsePasskey(const Event& e) {
    if (e.code != ev::UserPasskeyNotification || e.params.size() < 10) return std::nullopt;
    const auto& p = e.params;
    const uint32_t n = p[6] | p[7] << 8 | p[8] << 16 | static_cast<uint32_t>(p[9]) << 24;
    return n <= 999999 ? std::optional{n} : std::nullopt;
}
struct LinkKeyNote { BdAddr addr; LinkKey key; uint8_t type; };
inline std::optional<LinkKeyNote> parseLinkKeyNotification(const Event& e) {
    if (e.code != ev::LinkKeyNotification || e.params.size() < 23) return std::nullopt;
    LinkKeyNote n{readAddr(e.params), {}, e.params[22]};
    std::copy_n(e.params.begin() + 6, 16, n.key.begin());
    return n;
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
