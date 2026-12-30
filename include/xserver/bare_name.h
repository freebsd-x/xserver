#pragma once
// A computer's IPv4 address by its bare name ("NAS", "DESKTOP-AB12"), when DNS doesn't know it:
// asked the way Windows asks, LLMNR (RFC 4795) first, then a NetBIOS broadcast (RFC 1002).
// For xsmb, before its sandbox. Only names without a dot; only the local network is asked.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <strings.h>

#include <chrono>
#include <cstring>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "xserver/mdns_parse.h"
#include "xserver/netbios.h"

namespace fbx::xserver::bare {

// Where to ask (tests: loopback and ports of their own).
struct Where {
    sockaddr_in llmnr{};     // 224.0.0.252:5355
    sockaddr_in netbios{};   // 255.255.255.255:137
    int wait_ms = 1000;      // for each of the two
};

inline Where standard() {
    Where w;
    w.llmnr.sin_family = AF_INET;
    w.llmnr.sin_port = htons(5355);
    w.llmnr.sin_addr.s_addr = htonl(0xE00000FC);
    w.netbios.sin_family = AF_INET;
    w.netbios.sin_port = htons(137);
    w.netbios.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    return w;
}

// Whether a name is one to ask this way: 1 to 15 letters, digits and '-', no dot.
inline bool isBare(std::string_view name) {
    if (name.empty() || name.size() > 15) return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

namespace detail {

inline uint16_t newId() {
    static std::mt19937 g(std::random_device{}());
    return static_cast<uint16_t>(g());
}

inline std::vector<uint8_t> llmnrQuery(std::string_view name, uint16_t id) {
    std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF), 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    q.push_back(static_cast<uint8_t>(name.size()));
    q.insert(q.end(), name.begin(), name.end());
    q.insert(q.end(), {0, 0, 1, 0, 1});   // A, IN
    return q;
}

// Sends `q` to `to` and waits for an answer `read` accepts, until the time is up.
template <class Read>
std::optional<sockaddr_in> ask(const sockaddr_in& to, const std::vector<uint8_t>& q, int wait_ms, bool broadcast, Read read) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return std::nullopt;
    const int one = 1, ttl = 1;
    if (broadcast) ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    std::optional<sockaddr_in> got;
    if (::sendto(fd, q.data(), q.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to) == static_cast<ssize_t>(q.size())) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        uint8_t buf[1500];
        while (!got) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            if (left <= 0) break;
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, static_cast<int>(left)) != 1) break;
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n > 0) got = read(buf, static_cast<size_t>(n));
        }
    }
    ::close(fd);
    return got;
}

}  // namespace detail

// The address, or nullopt if neither way found it.
inline std::optional<sockaddr_in> lookup(std::string_view name, const Where& w = standard()) {
    if (!isBare(name)) return std::nullopt;
    auto at = [](uint32_t be) { sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = be; return a; };

    const uint16_t lid = detail::newId();
    auto got = detail::ask(w.llmnr, detail::llmnrQuery(name, lid), w.wait_ms, false, [&](const uint8_t* p, size_t n) -> std::optional<sockaddr_in> {
        if (n < 12 || static_cast<uint16_t>(p[0] << 8 | p[1]) != lid || !(p[2] & 0x80) || (p[3] & 0x0F)) return std::nullopt;
        for (const auto& r : mdns::parseResponse(p, n)) {
            in_addr a{};
            if (r.type == mdns::kTypeA && r.name.size() == name.size() && ::strncasecmp(r.name.data(), name.data(), name.size()) == 0 && ::inet_pton(AF_INET, r.address.c_str(), &a) == 1)
                return at(a.s_addr);
        }
        return std::nullopt;
    });
    if (got) return got;

    const uint16_t nid = detail::newId();
    return detail::ask(w.netbios, netbios::query(name, nid), w.wait_ms, true, [&](const uint8_t* p, size_t n) -> std::optional<sockaddr_in> {
        const auto a = netbios::readAnswer(p, n, name, nid);
        if (!a) return std::nullopt;
        uint32_t be;
        std::memcpy(&be, a->data(), 4);
        return at(be);
    });
}

}  // namespace fbx::xserver::bare
