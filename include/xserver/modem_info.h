// SPDX-License-Identifier: MIT
// What a mobile modem says, read into one shape (the modem service, com.freebsdx.Modem).
//
// Three kinds of modem, three ways to ask them (ROADMAP "Mobile internet"):
//  - MBIM (umb(4): newer dongles, laptops' and tablets' built-in modems): the driver's
//    SIOCGUMBINFO answer, `UmbInfo` below, any user may ask for;
//  - AT commands on a serial port (u3g(4), uhso(4): /dev/cuaU*): the replies to AT+CPIN?,
//    AT+CSQ, AT+COPS? and AT+CREG?;
//  - a dongle or a phone that is a network card to the computer (cdce, urndis, ipheth: ue0):
//    nothing to ask but whether it is one, from its USB vendor.
// No I/O here: the service does that, so all of this is tested apart (modem_info_test.cc).
#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace fbx::xserver::modem {

enum class Kind : uint8_t { NetworkCard = 0, Mbim = 1, Serial = 2 };
enum class Sim : uint8_t { Unknown = 0, Ready = 1, PinNeeded = 2, PukNeeded = 3, None = 4, Failed = 5 };
enum class Tech : uint8_t { Unknown = 0, G2 = 2, G3 = 3, G4 = 4 };
enum class Reg : uint8_t { Unknown = 0, Off = 1, Searching = 2, Home = 3, Roaming = 4, Denied = 5 };

constexpr int kUnknown = -999;   // (as the umb driver says it: UMB_VALUE_UNKNOWN)

struct Status {
    Kind kind = Kind::NetworkCard;
    Sim sim = Sim::Unknown;
    int pin_tries = -1;            // (left before the PUK is needed; -1: not said)
    Reg reg = Reg::Unknown;
    Tech tech = Tech::Unknown;
    std::string provider;
    int dbm = kUnknown;
    bool connected = false;
    bool roaming_allowed = false;
    uint64_t up_bps = 0, down_bps = 0;
};

// What the SIM made of a PIN: umb(4) only passes it on, and umbctl is done before the SIM has
// answered. `tries` were left before it was given; nothing while it hasn't said.
enum class PinSaid : uint8_t { Nothing, Right, Wrong, Failed };
inline PinSaid pinSaid(int tries, Sim now, int tries_now) {
    switch (now) {
    case Sim::Ready:     return PinSaid::Right;
    case Sim::PukNeeded: return PinSaid::Wrong;
    case Sim::None: case Sim::Failed: return PinSaid::Failed;
    case Sim::PinNeeded: return tries >= 0 && tries_now >= 0 && tries_now < tries ? PinSaid::Wrong : PinSaid::Nothing;
    default:             return PinSaid::Nothing;
    }
}

// Signal bars, 0 to 4, as phones show them, from the received strength (dBm); -1 unknown.
inline int bars(int dbm) {
    if (dbm == kUnknown || dbm > 0 || dbm < -140) return -1;
    if (dbm >= -85) return 4;
    if (dbm >= -95) return 3;
    if (dbm >= -105) return 2;
    if (dbm >= -112) return 1;
    return 0;
}

inline const char* techName(Tech t) {
    switch (t) {
    case Tech::G2: return "2G";
    case Tech::G3: return "3G";
    case Tech::G4: return "LTE";
    default: return "";
    }
}

// ── MBIM: the umb driver's answer to SIOCGUMBINFO ──
// The layout of FreeBSD 15's struct umb_info (sys/dev/usb/net/if_umbreg.h), which isn't
// installed with the system: written out here, its size checked below. Every field was held
// against the header itself (2026-12-31, FreeBSD 15.1's source).
// The driver gives it to anyone, the APN's user name and password among it (if_umb.c's
// SIOCGUMBINFO has no priv_check): the service clears those (forget()) as soon as it has read
// it, and fromUmb() never takes them.
struct UmbInfo {
    int32_t state;                 // enum umb_state: 0 down ... 6 connected, 7 up
    int32_t enable_roaming;
    int32_t pin_state;             // 0 required, 1 unlocked, 2 PUK required
    int32_t pin_attempts_left;
    int32_t activation;
    int32_t sim_state;             // MBIM_SIMSTATE_*
    int32_t regstate;              // MBIM_REGSTATE_*
    int32_t regmode;
    int32_t nwerror;
    int32_t packetstate;
    uint32_t supportedclasses, preferredclasses, highestclass, cellclass;
    uint16_t provider[20];
    uint16_t pn[22];
    uint16_t sid[15];
    uint16_t iccid[20];
    uint16_t roamingtxt[63];
    uint16_t devid[18];
    uint16_t fwinfo[30];
    uint16_t hwinfo[30];
    uint16_t apn[100];
    int32_t apnlen;
    uint16_t username[205];
    int32_t usernamelen;
    uint16_t password[205];
    int32_t passwordlen;
    int32_t rssi;                  // dBm, or kUnknown
    int32_t ber;
    int32_t hw_radio_on, sw_radio_on;
    uint64_t uplink_speed, downlink_speed;
    uint32_t ipv4dns[2];
};
static_assert(sizeof(UmbInfo) == 1568, "struct umb_info's layout (FreeBSD 15)");

// What the driver shouldn't have given: wiped where it was read.
inline void forget(UmbInfo& u) {
    volatile uint16_t* p = u.username;
    for (size_t i = 0; i < sizeof(u.username) / 2; ++i) p[i] = 0;
    p = u.password;
    for (size_t i = 0; i < sizeof(u.password) / 2; ++i) p[i] = 0;
    u.usernamelen = u.passwordlen = 0;
}

// A name the modem gives in UTF-16, as UTF-8; ends at the first 0.
inline std::string utf8(const uint16_t* s, size_t n) {
    std::string out;
    for (size_t i = 0; i < n && s[i]; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;
        }
        if (c < 0x20 || c == 0x7F) continue;          // (no control characters from a modem)
        if (c < 0x80) out += static_cast<char>(c);
        else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

inline Tech techOfClasses(uint32_t c) {
    if (c & 0x20) return Tech::G4;                                 // LTE
    if (c & (0x04 | 0x08 | 0x10 | 0x3F0000)) return Tech::G3;      // UMTS, HSPA, CDMA2000
    if (c & (0x01 | 0x02)) return Tech::G2;                        // GPRS, EDGE
    return Tech::Unknown;
}

inline Reg regOfMbim(int32_t r) {
    switch (r) {
    case 1: return Reg::Off;
    case 2: return Reg::Searching;
    case 3: return Reg::Home;
    case 4: case 5: return Reg::Roaming;
    case 6: return Reg::Denied;
    default: return Reg::Unknown;
    }
}

inline Status fromUmb(const UmbInfo& u) {
    Status s;
    s.kind = Kind::Mbim;
    switch (u.sim_state) {
    case 2: s.sim = Sim::None; break;                              // not inserted
    case 3: case 4: case 5: s.sim = Sim::Failed; break;            // bad, failed, not activated
    case 6: s.sim = u.pin_state == 2 ? Sim::PukNeeded : Sim::PinNeeded; break;   // locked
    case 1: s.sim = u.pin_state == 2 ? Sim::PukNeeded : u.pin_state == 0 ? Sim::PinNeeded : Sim::Ready; break;
    default: s.sim = Sim::Unknown; break;
    }
    s.pin_tries = (s.sim == Sim::PinNeeded || s.sim == Sim::PukNeeded) && u.pin_attempts_left >= 0 &&
                  u.pin_attempts_left < 100 ? u.pin_attempts_left : -1;
    s.reg = regOfMbim(u.regstate);
    s.tech = techOfClasses(u.cellclass);
    s.provider = utf8(u.provider, sizeof(u.provider) / sizeof(u.provider[0]));
    s.dbm = u.rssi;
    s.connected = u.state >= 6;
    s.roaming_allowed = u.enable_roaming != 0;
    s.up_bps = u.uplink_speed;
    s.down_bps = u.downlink_speed;
    return s;
}

// ── AT commands (3GPP TS 27.007) ──
// `reply` is all the modem said to one command; the line of interest is found in it.
namespace at {

inline std::optional<std::string_view> line(std::string_view reply, std::string_view prefix) {
    for (size_t at = reply.find(prefix); at != std::string_view::npos; at = reply.find(prefix, at + 1)) {
        if (at != 0 && reply[at - 1] != '\n' && reply[at - 1] != '\r') continue;
        size_t end = reply.find_first_of("\r\n", at);
        std::string_view v = reply.substr(at + prefix.size(), end == std::string_view::npos ? std::string_view::npos : end - at - prefix.size());
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        return v;
    }
    return std::nullopt;
}

inline bool ok(std::string_view reply) {
    return line(reply, "OK").has_value() && !line(reply, "ERROR").has_value() && !line(reply, "+CME ERROR").has_value();
}

// Whether all of an answer has come: its last line, to the end. (A number may come in two pieces.)
inline bool ended(std::string_view reply) {
    const size_t last = reply.find_last_of("\r\n");
    if (last == std::string_view::npos) return false;
    reply = reply.substr(0, last + 1);
    return line(reply, "OK") || line(reply, "ERROR") || line(reply, "+CME ERROR:");
}

// The leading number of `v` (and where it ended), or nothing.
inline std::optional<int> number(std::string_view& v) {
    while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
    int n = 0, digits = 0;
    while (!v.empty() && v.front() >= '0' && v.front() <= '9' && digits < 9) {
        n = n * 10 + (v.front() - '0');
        v.remove_prefix(1);
        ++digits;
    }
    if (!digits) return std::nullopt;
    if (!v.empty() && v.front() == ',') v.remove_prefix(1);
    return n;
}

// AT+CPIN? → +CPIN: READY | SIM PIN | SIM PUK; +CME ERROR: 10 is "no SIM". (PIN2 and PUK2 are for
// a few of the card's settings: it's open, and works.)
inline Sim sim(std::string_view reply) {
    if (auto v = line(reply, "+CPIN:")) {
        if (v->starts_with("READY")) return Sim::Ready;
        if (v->starts_with("SIM PIN2") || v->starts_with("SIM PUK2")) return Sim::Ready;
        if (v->starts_with("SIM PIN")) return Sim::PinNeeded;
        if (v->starts_with("SIM PUK")) return Sim::PukNeeded;
        return Sim::Failed;
    }
    if (auto e = line(reply, "+CME ERROR:")) {
        std::string_view v = *e;
        if (auto n = number(v)) return *n == 10 ? Sim::None : *n == 11 ? Sim::PinNeeded : *n == 12 ? Sim::PukNeeded : Sim::Failed;
        if (e->find("not inserted") != std::string_view::npos) return Sim::None;
    }
    return Sim::Unknown;
}

// AT+CSQ → +CSQ: <rssi>,<ber>; 0..31 is -113 dBm up in steps of 2, 99 unknown.
inline int dbm(std::string_view reply) {
    auto v = line(reply, "+CSQ:");
    if (!v) return kUnknown;
    std::string_view rest = *v;
    const auto n = number(rest);
    if (!n || *n > 31) return kUnknown;
    return -113 + 2 * *n;
}

// AT+COPS? → +COPS: <mode>[,<format>,"<operator>"[,<AcT>]]; AcT 0 GSM, 1-3 and 4-6 UMTS/HSPA, 7 LTE
// (9 its narrow kind; from 10 the 5G ones, shown as the LTE they come with).
inline void operatorOf(std::string_view reply, Status& s) {
    auto v = line(reply, "+COPS:");
    if (!v) return;
    std::string_view rest = *v;
    if (!number(rest)) return;
    if (!number(rest)) return;                    // (no operator: not registered)
    if (rest.empty() || rest.front() != '"') return;
    const size_t close = rest.find('"', 1);
    if (close == std::string_view::npos) return;
    std::string name(rest.substr(1, close - 1));
    std::string clean;
    for (char c : name) if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) clean += c;
    s.provider = clean.substr(0, 64);
    rest.remove_prefix(close + 1);
    if (!rest.empty() && rest.front() == ',') rest.remove_prefix(1);
    if (const auto act = number(rest)) s.tech = *act == 7 || *act >= 9 ? Tech::G4 : *act == 0 || *act == 1 || *act == 3 || *act == 8 ? Tech::G2 : Tech::G3;
}

// AT+CREG? → +CREG: <n>,<stat>; stat 0 off, 1 home, 2 searching, 3 denied, 5 roaming.
// AT+CEREG? is the same for LTE: a stick on LTE alone says 0 to the first.
inline Reg reg(std::string_view reply, std::string_view what = "+CREG:") {
    auto v = line(reply, what);
    if (!v) return Reg::Unknown;
    std::string_view rest = *v;
    auto first = number(rest);
    auto second = number(rest);
    const auto stat = second ? second : first;    // (some answer the stat alone)
    if (!stat) return Reg::Unknown;
    switch (*stat) {
    case 0: return Reg::Off;
    case 1: return Reg::Home;
    case 2: return Reg::Searching;
    case 3: return Reg::Denied;
    case 5: return Reg::Roaming;
    default: return Reg::Unknown;
    }
}

}  // namespace at

// ── A network card that is a modem ──
// From the USB device's pnpinfo (sysctl dev.<driver>.<n>.%pnpinfo, "vendor=0x12d1 ..."):
// a phone sharing its connection (ipheth, urndis), or cdce from a maker of modems. A cdce
// adapter of anyone else is an ordinary wired one.
inline std::optional<uint16_t> vendorOf(std::string_view pnpinfo) {
    const size_t at = pnpinfo.find("vendor=0x");
    if (at == std::string_view::npos) return std::nullopt;
    uint32_t v = 0;
    size_t i = at + 9, n = 0;
    for (; i < pnpinfo.size() && n < 4; ++i, ++n) {
        const char c = pnpinfo[i];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v * 16 + static_cast<uint32_t>(d);
    }
    if (n != 4) return std::nullopt;
    return static_cast<uint16_t>(v);
}

inline bool modemMaker(uint16_t vendor) {
    switch (vendor) {
    case 0x12d1:   // Huawei
    case 0x19d2:   // ZTE
    case 0x1199:   // Sierra Wireless
    case 0x2c7c:   // Quectel
    case 0x1e2d:   // Gemalto / Thales
    case 0x2cb7:   // Fibocom
    case 0x1bbb:   // Alcatel / TCL
    case 0x1410:   // Novatel
    case 0x0bdb:   // Ericsson
    case 0x413c:   // Dell's (Sierra and Foxconn inside)
    case 0x05c6:   // Qualcomm
    case 0x2001:   // D-Link
    case 0x1c9e:   // Longcheer
    case 0x2357:   // TP-Link
        return true;
    default:
        return false;
    }
}

// The driver of a ue interface and its pnpinfo → whether it's mobile internet.
inline bool networkCardIsModem(std::string_view driver, std::string_view pnpinfo) {
    if (driver == "ipheth" || driver == "urndis") return true;
    if (driver == "cdce") {
        const auto v = vendorOf(pnpinfo);
        return v && modemMaker(*v);
    }
    return false;
}

}  // namespace fbx::xserver::modem
