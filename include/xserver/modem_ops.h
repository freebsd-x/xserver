// SPDX-License-Identifier: MIT
// The modem's root requests (xsessiond's privileged verbs), checked and put into words for
// umbctl(8): what the compositor's modem service asks, and xsessiond does after checking it
// again here. No I/O: tested apart (modem_info_test.cc).
//
//   modem.pin         "umb0\n1234"                      the SIM's PIN, for an MBIM modem
//   modem.connect     "umb0\napn\nuser\npassword\n1"    the APN and roaming, then online
//                     "ue0\n\n\n\n0"                    a network-card modem: its address
//   modem.disconnect  "umb0"                            offline
//   modem.route       "umb0"                            the way out: Wi-Fi's while it has an address
//
// A PUK (the SIM blocked after three wrong PINs) isn't taken yet: umbctl sends no new PIN with
// it, which the SIM needs. A phone unblocks the SIM meanwhile.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::modemops {

inline constexpr const char* kModemPin        = "modem.pin";
inline constexpr const char* kModemConnect    = "modem.connect";
inline constexpr const char* kModemDisconnect = "modem.disconnect";
inline constexpr const char* kModemRoute      = "modem.route";

// "umb0" or "ue0" (up to three digits): the only interfaces these verbs touch.
inline bool interfaceOk(std::string_view s) {
    std::string_view digits;
    if (s.starts_with("umb")) digits = s.substr(3);
    else if (s.starts_with("ue")) digits = s.substr(2);
    else return false;
    if (digits.empty() || digits.size() > 3) return false;
    for (char c : digits) if (c < '0' || c > '9') return false;
    return true;
}

inline bool isMbim(std::string_view iface) { return iface.starts_with("umb"); }

inline bool pinOk(std::string_view pin) {
    if (pin.size() < 4 || pin.size() > 8) return false;
    for (char c : pin) if (c < '0' || c > '9') return false;
    return true;
}

// An APN is a name of letters, digits, dots and dashes (3GPP TS 23.003): 0 to 63 of them.
inline bool apnOk(std::string_view apn) {
    if (apn.size() > 63) return false;
    for (char c : apn) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

// A user name or password for the APN: printable, and nothing umbctl's file reads otherwise
// ("#" begins a comment there, a line ends the value).
inline bool credentialOk(std::string_view s) {
    if (s.size() > 47) return false;
    for (char c : s) if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E || c == '#') return false;
    return true;
}

// `arg` cut at its newlines into exactly `n` parts.
inline std::optional<std::vector<std::string>> parts(std::string_view arg, size_t n) {
    std::vector<std::string> out;
    size_t at = 0;
    for (;;) {
        const size_t nl = arg.find('\n', at);
        out.emplace_back(arg.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
        if (nl == std::string_view::npos) break;
        at = nl + 1;
    }
    if (out.size() != n) return std::nullopt;
    return out;
}

struct Pin { std::string iface, pin; };
inline std::optional<Pin> readPin(std::string_view arg) {
    auto p = parts(arg, 2);
    if (!p || !interfaceOk((*p)[0]) || !isMbim((*p)[0]) || !pinOk((*p)[1])) return std::nullopt;
    return Pin{(*p)[0], (*p)[1]};
}

struct Connect { std::string iface, apn, user, password; bool roaming = false; };
inline std::optional<Connect> readConnect(std::string_view arg) {
    auto p = parts(arg, 5);
    if (!p) return std::nullopt;
    auto& v = *p;
    if (!interfaceOk(v[0]) || !apnOk(v[1]) || !credentialOk(v[2]) || !credentialOk(v[3])) return std::nullopt;
    if (v[4] != "0" && v[4] != "1") return std::nullopt;
    if (!isMbim(v[0]) && (!v[1].empty() || !v[2].empty() || !v[3].empty())) return std::nullopt;   // (a network card has none)
    return Connect{v[0], v[1], v[2], v[3], v[4] == "1"};
}

inline bool disconnectOk(std::string_view arg) { return interfaceOk(arg); }

// What umbctl -f /dev/stdin is given: never its command line, which anyone can see (ps).
inline std::string umbctlPin(const Pin& p) { return "pin=" + p.pin + "\n"; }
inline std::string umbctlConnect(const Connect& c) {
    std::string t = "apn=" + c.apn + "\n";
    if (!c.user.empty()) t += "username=" + c.user + "\n";
    if (!c.password.empty()) t += "password=" + c.password + "\n";
    t += c.roaming ? "roaming\n" : "-roaming\n";
    return t;
}

// resolvconf(8)'s words for the DNS servers the modem was given (IPv4, network order as the
// driver keeps them); "" when it gave none.
inline std::string resolvConf(const uint32_t* dns, size_t n) {
    std::string t;
    for (size_t i = 0; i < n; ++i) {
        if (!dns[i]) continue;
        const auto* b = reinterpret_cast<const unsigned char*>(&dns[i]);
        t += "nameserver " + std::to_string(b[0]) + "." + std::to_string(b[1]) + "." + std::to_string(b[2]) + "." +
             std::to_string(b[3]) + "\n";
    }
    return t;
}

}  // namespace fbx::xserver::modemops
