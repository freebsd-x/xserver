#include "xserver/printers_nearby.h"

#include "xserver/unique_fd.h"

#include <chrono>
#include <cstdlib>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>

namespace fbx::xserver::printers {

namespace {

struct Link { in_addr_t address = 0, mask = 0; };                // (as on the wire)

// The networks this computer is on. Not a tunnel's: no printer's nearby there.
std::vector<Link> links() {
    std::vector<Link> out;
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return out;
    for (const ifaddrs* i = all; i && out.size() < 8; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST) || (i->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) continue;
        const Link l{reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr, reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr};
        if (l.mask != INADDR_NONE && l.mask != 0) out.push_back(l);
    }
    ::freeifaddrs(all);
    return out;
}

sockaddr_in to(in_addr_t a, int port) {
    sockaddr_in s{};
    s.sin_len = sizeof(s);
    s.sin_family = AF_INET;
    s.sin_port = htons(static_cast<uint16_t>(port));
    s.sin_addr.s_addr = a;
    return s;
}

}  // namespace

std::vector<Printer> look(const std::function<void(const Printer&)>& each, const std::atomic<bool>* stop) {
    using Clock = std::chrono::steady_clock;
    std::vector<Printer> all;
    const nearby::Test made_up = nearby::test();
    if (made_up.none) return all;
    const auto on = made_up.on ? std::vector<Link>{} : links();
    if (!made_up.on && on.empty()) return all;
    const auto near = [&](in_addr_t a) {
        if (made_up.on) return a == htonl(INADDR_LOOPBACK);
        return std::ranges::any_of(on, [a](const Link& l) { return a != l.address && (a & l.mask) == (l.address & l.mask); });
    };

    // From any port: the answers come straight back to it, and nothing here listens to others.
    const UniqueFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!fd.isValid()) return all;
    const unsigned char ttl = 255, none = 0;
    (void)::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    (void)::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &none, sizeof(none));   // (this computer isn't nearby)
    const uint16_t id = static_cast<uint16_t>(::arc4random_uniform(65535) + 1);
    const auto question = mdns::buildQuery(kServices, id);
    const auto ask = [&] {
        if (made_up.on) {
            const auto a = to(htonl(INADDR_LOOPBACK), made_up.bonjour);
            (void)::sendto(fd.get(), question.data(), question.size(), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
            return;
        }
        const auto a = to(htonl(0xE00000FB), 5353);              // 224.0.0.251
        for (const Link& l : on) {
            const in_addr from{l.address};
            if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_IF, &from, sizeof(from)) == 0)
                (void)::sendto(fd.get(), question.data(), question.size(), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
        }
    };

    const auto start = Clock::now(), again = start + std::chrono::milliseconds(500), until = start + std::chrono::milliseconds(1800);
    bool twice = false;
    ask();                                                       // (twice: a packet may be lost)
    for (auto now = start; now < until && !(stop && *stop); now = Clock::now()) {
        if (!twice && now >= again) { twice = true; ask(); }
        pollfd p{fd.get(), POLLIN, 0};
        (void)::poll(&p, 1, 100);
        for (int i = 0; i < 200; ++i) {
            uint8_t b[9000];
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            const ssize_t n = ::recvfrom(fd.get(), b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &size);
            if (n <= 0) break;
            if (n < 12 || (b[0] << 8 | b[1]) != id || !near(from.sin_addr.s_addr)) continue;
            char who[INET_ADDRSTRLEN];
            if (!::inet_ntop(AF_INET, &from.sin_addr, who, sizeof(who))) continue;
            const auto before = all;
            add(all, read(mdns::parseResponse(b, static_cast<size_t>(n)), who, [&](const std::string& said) {
                in_addr a{};
                return ::inet_pton(AF_INET, said.c_str(), &a) == 1 && near(a.s_addr);
            }));
            if (each)
                for (size_t k = 0; k < all.size(); ++k) if (k >= before.size() || !(all[k] == before[k])) each(all[k]);
        }
    }
    return all;
}

}  // namespace fbx::xserver::printers
