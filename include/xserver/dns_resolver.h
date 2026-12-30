#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <string>
#include <string_view>

// Pure helpers for com.freebsdx.DnsConfig (resolver settings). Dependency-free /
// unit-testable. (firstNameserver for reading current resolv.conf lives in
// net_config.h / netcfg.)
namespace fbx::xserver::dnsresolver {

// A server is an address, 9.9.9.9 or 2620:fe::fe, or "" for none. A name wouldn't do: without a
// server there's nothing to look it up with, and nothing on the network would be found any more.
// (Nothing else gets by either: a new line would be a directive of its own.)
inline bool validServer(std::string_view given) noexcept {
    char s[INET6_ADDRSTRLEN + 1]{};
    if (given.empty()) return true;
    if (given.size() >= sizeof(s) || given.find('\0') != std::string_view::npos) return false;
    given.copy(s, given.size());
    in6_addr to;                                                   // (room for either kind)
    return ::inet_pton(AF_INET, s, &to) == 1 || ::inet_pton(AF_INET6, s, &to) == 1;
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
