#pragma once

#include <string>
#include <string_view>

// Pure helpers for com.freebsdx.DnsConfig (resolver settings). Dependency-free /
// unit-testable. (firstNameserver for reading current resolv.conf lives in
// net_config.h / netcfg.)
namespace fbx::xserver::dnsresolver {

// A resolver field (IPv4/IPv6/hostname) is valid when empty or composed only of
// [0-9 a-z A-Z . : -] — rejects whitespace/newlines so a value can't inject
// extra resolv.conf directives.
inline bool validField(std::string_view s) noexcept {
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == ':' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// The first line of a resolv.conf that has the user's own servers.
inline constexpr std::string_view kOurs = "# written by com.freebsdx.DnsConfig\n";

// resolv.conf body for an explicit primary/secondary pair ("" when there's neither).
inline std::string resolvConfBody(std::string_view primary, std::string_view secondary) {
    std::string s;
    if (!primary.empty())   s += "nameserver " + std::string(primary) + "\n";
    if (!secondary.empty()) s += "nameserver " + std::string(secondary) + "\n";
    if (!s.empty()) s = std::string(kOurs) + s;
    return s;
}

// Back to the network's own servers: only from a resolv.conf written here (another program's,
// a VPN's say, stays), and only if a network has given some (`given`: what resolvconf -l
// says), or there would be none at all.
enum class Back { Yes, NotOurs, NoneGiven };
inline Back backToNetwork(std::string_view resolv_conf, std::string_view given) noexcept {
    if (!resolv_conf.starts_with(kOurs)) return Back::NotOurs;
    return given.starts_with("nameserver ") || given.find("\nnameserver ") != std::string_view::npos ? Back::Yes : Back::NoneGiven;
}

}  // namespace fbx::xserver::dnsresolver
