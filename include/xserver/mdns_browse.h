#pragma once
// One look around the local network for these service types (DNS-SD over mDNS), the
// answers gathered for `wait_ms`. Asked from port 5353 in the mDNS group where that's free
// to share (answers sent to the group are heard too), else from any port (a "legacy"
// query: answered straight back). No daemon, no root.
#include "xserver/mdns_parse.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <random>

namespace fbx::xserver::mdns {

inline std::vector<Instance> browse(const std::vector<std::string>& services, int wait_ms = 1500) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    const int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in me{};
    me.sin_family = AF_INET;
    me.sin_port = htons(5353);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    bool in_group = false;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&me), sizeof me) == 0) {
        ip_mreq m{};
        m.imr_multiaddr.s_addr = htonl(0xE00000FB);   // 224.0.0.251
        m.imr_interface.s_addr = htonl(INADDR_ANY);
        in_group = ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0;
    }
    const unsigned char ttl = 255;
    (void)::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(5353);
    to.sin_addr.s_addr = htonl(0xE00000FB);
    const uint16_t id = static_cast<uint16_t>(std::random_device{}() | 1);
    // (From 5353 a query's id is 0: answers to the group carry 0 too.)
    const std::vector<uint8_t> query = buildQuery(services, in_group ? 0 : id);
    std::vector<Record> records;
    const auto start = std::chrono::steady_clock::now();
    const auto ask = [&] { return ::sendto(fd, query.data(), query.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to) >= 0; };
    // Asked twice (a packet may be lost), the second time halfway.
    bool asked_again = false;
    if (ask()) {
        while (true) {
            const int elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
            if (elapsed >= wait_ms) break;
            if (!asked_again && elapsed >= wait_ms / 2) {
                asked_again = true;
                (void)ask();
            }
            const int until_next = asked_again ? wait_ms - elapsed : wait_ms / 2 - elapsed;
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, std::max(1, until_next)) <= 0) continue;
            uint8_t buf[9000];
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 12) continue;
            const uint16_t got_id = static_cast<uint16_t>(buf[0] << 8 | buf[1]);
            if (got_id != 0 && got_id != id) continue;
            auto got = parseResponse(buf, static_cast<size_t>(n));   // (queries, ours looped back among them, give nothing)
            records.insert(records.end(), got.begin(), got.end());
            if (records.size() > 2000) break;
        }
    }
    ::close(fd);
    return instances(records, services);
}

}  // namespace fbx::xserver::mdns
