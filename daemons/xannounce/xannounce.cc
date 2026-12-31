// xannounce: says on the local network that this computer shares folders, while it does, so
// others list it: by mDNS / DNS-SD ("_smb._tcp", and its name "osx.local") for macOS's Finder
// and our own Files, and by WS-Discovery (UDP 3702, its name over HTTP on 5357) for Windows'
// Network list; and answers LLMNR (UDP 5355) for its bare name, which Windows asks when
// "\\OSX\" is typed; and NetBIOS name queries (UDP 137) for Windows with LLMNR switched off, on
// a socket xsessiond opened (the port is root's) and handed over as --netbios-fd. xsessiond starts it while a folder is shared and stops it after.
//
// It never runs as root: none of those ports needs privilege, so before reading anything from
// the network it becomes "nobody". It holds no file and no password; what it knows is in its
// arguments and this computer's addresses. Each network is told only its own address of ours.
//
//   xannounce --name OSX --host osx --port 445 [--mdns-port 5353] [--wsd-port 3702]
//             [--http-port 5357] [--llmnr-port 5355] [--netbios-fd N | --netbios-port N] [--loopback]
//             [--only-interface NAME]
//
// --loopback (tests): 127.0.0.1 only, no multicast; it answers only questions sent to it.
// --only-interface (tests): that interface alone, multicast and all, even a loopback one (lo0:
// IPv6 without a network that has it).
#include "xserver/mdns_answer.h"
#include "xserver/wsd_answer.h"
#include "xserver/netbios.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <sys/resource.h>
#include <sys/procctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace mdns = fbx::xserver::mdns;
namespace wsd = fbx::xserver::wsd;

namespace {

volatile sig_atomic_t g_stop = 0;

struct Options {
    std::string name, host;
    uint16_t port = 445, mdns_port = 5353, wsd_port = 3702, http_port = 5357, llmnr_port = 5355;
    int netbios_fd = -1;             // UDP 137, opened by xsessiond (root's port)
    uint16_t netbios_port = 0;       // (tests: one of its own, opened here)
    std::string shown, host_now;   // the names used by mDNS: these, or "OSX (2)", "osx-2" if taken
    bool loopback = false;
    std::string only_interface;
};

// An address of ours, and its network (to tell who's on the link).
struct Iface {
    unsigned index = 0;
    bool six = false;
    std::array<uint8_t, 16> addr{}, mask{};
};

constexpr size_t kMostAddresses = 8;

std::vector<Iface> interfaces(bool loopback, const std::string& only = {}) {
    std::vector<Iface> out;
    if (loopback) {
        Iface i;
        i.index = 0;
        i.addr[0] = 127, i.addr[3] = 1;
        i.mask[0] = 255;
        out.push_back(i);
        return out;
    }
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return out;
    for (ifaddrs* a = all; a; a = a->ifa_next) {
        if (!a->ifa_addr || !a->ifa_netmask || !(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_MULTICAST)) continue;
        if (only.empty() ? (a->ifa_flags & IFF_LOOPBACK) != 0 : only != a->ifa_name) continue;
        Iface i;
        i.index = ::if_nametoindex(a->ifa_name);
        if (a->ifa_addr->sa_family == AF_INET) {
            std::memcpy(i.addr.data(), &reinterpret_cast<sockaddr_in*>(a->ifa_addr)->sin_addr, 4);
            std::memcpy(i.mask.data(), &reinterpret_cast<sockaddr_in*>(a->ifa_netmask)->sin_addr, 4);
        } else if (a->ifa_addr->sa_family == AF_INET6) {
            i.six = true;
            std::memcpy(i.addr.data(), &reinterpret_cast<sockaddr_in6*>(a->ifa_addr)->sin6_addr, 16);
            std::memcpy(i.mask.data(), &reinterpret_cast<sockaddr_in6*>(a->ifa_netmask)->sin6_addr, 16);
        } else {
            continue;
        }
        if (std::count_if(out.begin(), out.end(), [&](const Iface& o) { return o.six == i.six; }) < static_cast<long>(kMostAddresses)) out.push_back(i);
    }
    ::freeifaddrs(all);
    return out;
}

bool linkLocal6(const uint8_t* a) { return a[0] == 0xFE && (a[1] & 0xC0) == 0x80; }

// What's said of this computer on one interface: that interface's addresses only (never those
// of another network, a VPN's say), and an IPv6 one only if reachable beyond the link (a
// link-local one means nothing without the interface it's on).
mdns::Me me(const Options& o, const std::vector<Iface>& ifs, unsigned index) {
    mdns::Me m;
    m.instance = o.shown;
    m.host = o.host_now;
    m.port = o.port;
    for (const Iface& i : ifs) {
        if (i.index != index) continue;
        if (!i.six) m.v4.push_back({i.addr[0], i.addr[1], i.addr[2], i.addr[3]});
        else if (!linkLocal6(i.addr.data())) m.v6.push_back(i.addr);
    }
    return m;
}

// The interface whose network a question came from (none: not from this computer's own
// links, and so ignored: RFC 6762 §11). An IPv6 link-local one says its interface itself.
std::optional<unsigned> linkOf(const sockaddr_storage& from, const std::vector<Iface>& ifs) {
    if (from.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in*>(&from)->sin_addr);
        for (const Iface& i : ifs) {
            if (i.six) continue;
            bool same = true;
            for (int b = 0; b < 4; ++b) same = same && (a[b] & i.mask[b]) == (i.addr[b] & i.mask[b]);
            if (same) return i.index;
        }
        return std::nullopt;
    }
    if (from.ss_family == AF_INET6) {
        const auto& in6 = *reinterpret_cast<const sockaddr_in6*>(&from);
        const auto* a = reinterpret_cast<const uint8_t*>(&in6.sin6_addr);
        if (linkLocal6(a)) {
            for (const Iface& i : ifs)
                if (i.index == in6.sin6_scope_id) return i.index;
            return std::nullopt;
        }
        for (const Iface& i : ifs) {
            if (!i.six) continue;
            bool same = true;
            for (int b = 0; b < 16; ++b) same = same && (a[b] & i.mask[b]) == (i.addr[b] & i.mask[b]);
            if (same) return i.index;
        }
    }
    return std::nullopt;
}

std::vector<unsigned> indexes(const std::vector<Iface>& ifs) {
    std::vector<unsigned> out;
    for (const Iface& i : ifs)
        if (std::find(out.begin(), out.end(), i.index) == out.end()) out.push_back(i.index);
    return out;
}

int open4(const Options& o, const std::vector<Iface>& ifs) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);   // (beside another responder)
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(o.mdns_port);
    a.sin_addr.s_addr = htonl(o.loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(fd); return -1; }
    if (!o.loopback) {
        const unsigned char ttl = 255;
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
        for (const Iface& i : ifs) {
            if (i.six) continue;
            ip_mreq m{};
            m.imr_multiaddr.s_addr = htonl(0xE00000FB);   // 224.0.0.251
            std::memcpy(&m.imr_interface, i.addr.data(), 4);
            ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);   // (EADDRINUSE: joined already)
        }
    }
    return fd;
}

int open6(const Options& o, const std::vector<Iface>& ifs) {
    if (o.loopback) return -1;
    const int fd = ::socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(o.mdns_port);
    a.sin6_addr = in6addr_any;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(fd); return -1; }
    const int hops = 255;
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof hops);
    std::vector<unsigned> joined;
    for (const Iface& i : ifs) {
        if (!i.six || std::find(joined.begin(), joined.end(), i.index) != joined.end()) continue;
        ipv6_mreq m{};
        ::inet_pton(AF_INET6, "ff02::fb", &m.ipv6mr_multiaddr);
        m.ipv6mr_interface = i.index;
        if (::setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof m) == 0) joined.push_back(i.index);
    }
    return fd;
}

// To everyone on one interface's link (by that interface: it may not be the default route's).
void multicast(int fd4, int fd6, const std::vector<Iface>& ifs, unsigned index, uint16_t port, const std::vector<uint8_t>& pkt) {
    if (pkt.empty()) return;
    bool sent4 = false, sent6 = false;
    for (const Iface& i : ifs) {
        if (i.index != index) continue;
        if (!i.six && fd4 >= 0 && !sent4) {
            sent4 = true;
            in_addr via{};
            std::memcpy(&via, i.addr.data(), 4);
            ::setsockopt(fd4, IPPROTO_IP, IP_MULTICAST_IF, &via, sizeof via);
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(port);
            to.sin_addr.s_addr = htonl(0xE00000FB);
            ::sendto(fd4, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
        } else if (i.six && fd6 >= 0 && !sent6) {
            sent6 = true;
            const unsigned via = i.index;
            ::setsockopt(fd6, IPPROTO_IPV6, IPV6_MULTICAST_IF, &via, sizeof via);
            sockaddr_in6 to{};
            to.sin6_family = AF_INET6;
            to.sin6_port = htons(port);
            ::inet_pton(AF_INET6, "ff02::fb", &to.sin6_addr);
            to.sin6_scope_id = i.index;
            ::sendto(fd6, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
        }
    }
}

bool sameAddresses(const std::vector<Iface>& a, const std::vector<Iface>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].six != b[i].six || a[i].addr != b[i].addr || a[i].index != b[i].index) return false;
    return true;
}

// Never root: "nobody" before anything is read from the network.
bool dropRoot() {
    if (::geteuid() != 0 && ::getuid() != 0) return true;
    const passwd* pw = ::getpwnam("nobody");
    if (!pw || pw->pw_uid == 0) return false;
    const gid_t g = pw->pw_gid;
    if (::setgroups(1, &g) != 0 || ::setgid(g) != 0 || ::setuid(pw->pw_uid) != 0) return false;
    return ::setuid(0) != 0;   // (and no way back)
}

// ── WS-Discovery ───────────────────────────────────────────────────────────

constexpr uint32_t kWsdGroup = 0xEFFFFFFA;   // 239.255.255.250
constexpr size_t kMostHttp = 8;

// The IPv4 address of ours on an interface, as text ("" if it has none).
std::string address4(const std::vector<Iface>& ifs, unsigned index) {
    for (const Iface& i : ifs)
        if (i.index == index && !i.six) {
            char t[INET_ADDRSTRLEN] = "";
            ::inet_ntop(AF_INET, i.addr.data(), t, sizeof t);
            return t;
        }
    return "";
}

std::string newId() {
    uint8_t b[16];
    ::arc4random_buf(b, sizeof b);
    return wsd::uuid(b);
}

void joinWsd(int fd, const std::vector<Iface>& ifs) {
    for (const Iface& i : ifs) {
        if (i.six) continue;
        ip_mreq m{};
        m.imr_multiaddr.s_addr = htonl(kWsdGroup);
        std::memcpy(&m.imr_interface, i.addr.data(), 4);
        ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
    }
}

int openWsd(const Options& o, const std::vector<Iface>& ifs) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(o.wsd_port);
    a.sin_addr.s_addr = htonl(o.loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(fd); return -1; }
    if (!o.loopback) {
        const unsigned char ttl = 1;   // (SOAP-over-UDP: the link alone)
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
        joinWsd(fd, ifs);
    }
    return fd;
}

int openHttp(const Options& o) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(o.http_port);
    a.sin_addr.s_addr = htonl(o.loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 8) != 0) { ::close(fd); return -1; }
    return fd;
}

// And over IPv6: ff02::c on each interface that has IPv6. (What's given there is the link's
// IPv4 address, which the HTTP side serves: Windows asks over both and takes either; a link
// without IPv4 isn't answered.)
void joinWsd6(int fd, const std::vector<Iface>& ifs) {
    std::vector<unsigned> joined;
    for (const Iface& i : ifs) {
        if (!i.six || std::find(joined.begin(), joined.end(), i.index) != joined.end()) continue;
        ipv6_mreq m{};
        ::inet_pton(AF_INET6, "ff02::c", &m.ipv6mr_multiaddr);
        m.ipv6mr_interface = i.index;
        if (::setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof m) == 0 || errno == EADDRINUSE) joined.push_back(i.index);
        else std::fprintf(stderr, "xannounce: ff02::c not joined on interface %u: %s\n", i.index, std::strerror(errno));
    }
    if (joined.empty()) std::fprintf(stderr, "xannounce: WS-Discovery over IPv6 on no interface\n");
}

int openWsd6(const Options& o, const std::vector<Iface>& ifs) {
    if (o.loopback) return -1;
    const int fd = ::socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1, hops = 1;   // (SOAP-over-UDP: the link alone)
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(o.wsd_port);
    a.sin6_addr = in6addr_any;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        std::fprintf(stderr, "xannounce: no WS-Discovery over IPv6 (port %u): %s\n", o.wsd_port, std::strerror(errno));
        ::close(fd);
        return -1;
    }
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof hops);
    joinWsd6(fd, ifs);
    return fd;
}

// To everyone on one interface's link, twice (SOAP-over-UDP: a datagram may be lost).
void multicastWsd(int fd, const std::vector<Iface>& ifs, unsigned index, uint16_t port, const std::string& text) {
    if (fd < 0 || text.empty()) return;
    for (const Iface& i : ifs) {
        if (i.index != index || i.six) continue;
        in_addr via{};
        std::memcpy(&via, i.addr.data(), 4);
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &via, sizeof via);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = htonl(kWsdGroup);
        for (int k = 0; k < 2; ++k) ::sendto(fd, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
        return;
    }
}
// The same over IPv6, if that interface has it.
void multicastWsd6(int fd, const std::vector<Iface>& ifs, unsigned index, uint16_t port, const std::string& text) {
    if (fd < 0 || text.empty()) return;
    if (std::none_of(ifs.begin(), ifs.end(), [&](const Iface& i) { return i.index == index && i.six; })) return;
    unsigned via = index;
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &via, sizeof via);
    sockaddr_in6 to{};
    to.sin6_family = AF_INET6;
    to.sin6_port = htons(port);
    ::inet_pton(AF_INET6, "ff02::c", &to.sin6_addr);
    to.sin6_scope_id = index;
    for (int k = 0; k < 2; ++k) ::sendto(fd, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
}

// ── LLMNR ──────────────────────────────────────────────────────────────────

constexpr uint32_t kLlmnrGroup = 0xE00000FC;   // 224.0.0.252

void joinLlmnr(int fd, const std::vector<Iface>& ifs) {
    for (const Iface& i : ifs) {
        if (i.six) continue;
        ip_mreq m{};
        m.imr_multiaddr.s_addr = htonl(kLlmnrGroup);
        std::memcpy(&m.imr_interface, i.addr.data(), 4);
        ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
    }
}

int openLlmnr(const Options& o, const std::vector<Iface>& ifs) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(o.llmnr_port);
    a.sin_addr.s_addr = htonl(o.loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(fd); return -1; }
    if (!o.loopback) joinLlmnr(fd, ifs);
    return fd;
}

// And over IPv6 (ff02::1:3 on each interface), as Windows asks too.
void joinLlmnr6(int fd, const std::vector<Iface>& ifs) {
    std::vector<unsigned> joined;
    for (const Iface& i : ifs) {
        if (!i.six || std::find(joined.begin(), joined.end(), i.index) != joined.end()) continue;
        ipv6_mreq m{};
        ::inet_pton(AF_INET6, "ff02::1:3", &m.ipv6mr_multiaddr);
        m.ipv6mr_interface = i.index;
        if (::setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &m, sizeof m) == 0 || errno == EADDRINUSE) joined.push_back(i.index);
    }
}

int openLlmnr6(const Options& o, const std::vector<Iface>& ifs) {
    if (o.loopback) return -1;
    const int fd = ::socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int one = 1;
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(o.llmnr_port);
    a.sin6_addr = in6addr_any;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(fd); return -1; }
    joinLlmnr6(fd, ifs);
    return fd;
}

// One asking for our name over HTTP: what's come of the request, until when it may take.
struct HttpAsk {
    int fd = -1;
    std::string in;
    std::chrono::steady_clock::time_point until;
};

bool number(const char* s, uint16_t& out) {
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (!end || *end || v < 1 || v > 65535) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool more = i + 1 < argc;
        if (a == "--name" && more) o.name = argv[++i];
        else if (a == "--host" && more) o.host = mdns::hostLabel(argv[++i]);
        else if (a == "--port" && more && number(argv[++i], o.port)) {}
        else if (a == "--mdns-port" && more && number(argv[++i], o.mdns_port)) {}
        else if (a == "--wsd-port" && more && number(argv[++i], o.wsd_port)) {}
        else if (a == "--http-port" && more && number(argv[++i], o.http_port)) {}
        else if (a == "--llmnr-port" && more && number(argv[++i], o.llmnr_port)) {}
        else if (a == "--netbios-port" && more && number(argv[++i], o.netbios_port)) {}
        else if (a == "--netbios-fd" && more) {
            uint16_t fd = 0;
            if (!number(argv[++i], fd) || fd < 3 || fd > 255) { std::fprintf(stderr, "xannounce: --netbios-fd: a descriptor from 3\n"); return 2; }
            o.netbios_fd = fd;
        }
        else if (a == "--loopback") o.loopback = true;
        else if (a == "--only-interface" && more) o.only_interface = argv[++i];
        else { std::fprintf(stderr, "xannounce: usage: xannounce --name NAME --host HOST --port N [--mdns-port N] [--wsd-port N] [--http-port N] [--llmnr-port N] [--netbios-fd N | --netbios-port N] [--loopback] [--only-interface NAME]\n"); return 2; }
    }
    if (o.name.empty() || o.name.size() > 63 || o.name.find('.') != std::string::npos) { std::fprintf(stderr, "xannounce: a name, of at most 63 letters, without dots\n"); return 2; }
    if (o.host.empty()) o.host = mdns::hostLabel(o.name);
    o.shown = o.name;
    o.host_now = o.host;

    if (!dropRoot()) { std::fprintf(stderr, "xannounce: can't stop being root\n"); return 1; }
    // Ended with the listener that started it, even if that one dies (xsessiond, a test): a
    // computer that stopped sharing mustn't go on saying it's there. (Set after becoming
    // "nobody": a change of who it is may clear it.)
    {
        int sig = SIGTERM;
        (void)::procctl(P_PID, 0, PROC_PDEATHSIG_CTL, &sig);
        if (::getppid() == 1) return 0;   // (it went before that took hold)
    }
    ::setsid();
    const rlimit none{0, 0};
    ::setrlimit(RLIMIT_NPROC, &none);   // (never a process of its own)

    struct sigaction sa{};
    sa.sa_handler = [](int) { g_stop = 1; };
    sigemptyset(&sa.sa_mask);
    for (const int sig : {SIGTERM, SIGINT, SIGHUP}) ::sigaction(sig, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    std::vector<Iface> ifs = interfaces(o.loopback, o.only_interface);
    const int fd4 = open4(o, ifs), fd6 = open6(o, ifs);
    if (fd4 < 0 && fd6 < 0) { std::fprintf(stderr, "xannounce: port %u: %s\n", o.mdns_port, std::strerror(errno)); return 1; }
    // (WS-Discovery is Windows' alone: without it, mDNS goes on.)
    const int wfd = openWsd(o, ifs), hfd = wfd >= 0 ? openHttp(o) : -1, wfd6 = hfd >= 0 ? openWsd6(o, ifs) : -1;
    if (wfd < 0 || hfd < 0) std::fprintf(stderr, "xannounce: WS-Discovery (ports %u, %u): %s\n", o.wsd_port, o.http_port, std::strerror(errno));
    const int lfd = openLlmnr(o, ifs), lfd6 = openLlmnr6(o, ifs);
    // NetBIOS: the socket handed over (a datagram one, or it isn't used), or a test's own.
    int nfd = o.netbios_fd;
    if (nfd >= 0) {
        int type = 0;
        socklen_t tl = sizeof type;
        if (::getsockopt(nfd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_DGRAM) nfd = -1;
        else ::fcntl(nfd, F_SETFD, FD_CLOEXEC);
    } else if (o.netbios_port) {
        nfd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(o.netbios_port);
        a.sin_addr.s_addr = htonl(o.loopback ? INADDR_LOOPBACK : INADDR_ANY);
        if (nfd >= 0 && ::bind(nfd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(nfd); nfd = -1; }
    }
    if (lfd < 0) std::fprintf(stderr, "xannounce: LLMNR (port %u): %s\n", o.llmnr_port, std::strerror(errno));
    wsd::Me wme;
    wme.id = wsd::idFor(o.name);
    wme.name = o.name;
    wme.instance = static_cast<uint64_t>(::time(nullptr));
    wme.http_port = o.http_port;
    uint64_t wsd_number = 0;
    std::deque<std::string> wsd_seen;                        // (a Probe comes several times)
    std::vector<HttpAsk> asks;

    using Clock = std::chrono::steady_clock;
    auto said = Clock::now() - std::chrono::hours(1);       // the last multicast answer
    std::vector<uint8_t> said_what;
    auto looked = Clock::now();                              // addresses last read
    int announced = 0;                                       // (twice, a second apart)
    auto next_announce = Clock::now();
    // First, whether the names are taken (§8.1): three probes 250 ms apart, then 250 ms more for
    // answers. (Not on 127.0.0.1: nobody else is there.)
    bool probed = o.loopback;
    int probes = 0, tries = 1;
    auto next_probe = Clock::now();
    if (probed) std::fprintf(stderr, "xannounce: %s on port %u, as %s.local\n", o.shown.c_str(), o.mdns_port, o.host_now.c_str());
    uint8_t buf[9000];

    while (!g_stop) {
        const auto now = Clock::now();
        if (!probed && now >= next_probe) {
            if (probes < 3) {
                for (const unsigned at : indexes(ifs)) multicast(fd4, fd6, ifs, at, o.mdns_port, mdns::probe(me(o, ifs, at)));
                ++probes;
                next_probe = now + std::chrono::milliseconds(250);
            } else {
                probed = true;
                next_announce = now;
                std::fprintf(stderr, "xannounce: %s on port %u, as %s.local\n", o.shown.c_str(), o.mdns_port, o.host_now.c_str());
            }
        }
        if (!o.loopback && probed && announced < 2 && now >= next_announce) {
            for (const unsigned at : indexes(ifs)) {
                multicast(fd4, fd6, ifs, at, o.mdns_port, mdns::announcement(me(o, ifs, at)));
                if (announced == 0 && hfd >= 0)
                    if (const std::string a4 = address4(ifs, at); !a4.empty()) {
                        multicastWsd(wfd, ifs, at, o.wsd_port, wsd::hello(wme, a4, newId(), ++wsd_number));
                        multicastWsd6(wfd6, ifs, at, o.wsd_port, wsd::hello(wme, a4, newId(), ++wsd_number));
                    }
            }
            ++announced;
            next_announce = now + std::chrono::seconds(1);
        }
        if (!o.loopback && now - looked > std::chrono::seconds(15)) {   // (Wi-Fi joined, or left)
            looked = now;
            auto fresh = interfaces(false, o.only_interface);
            if (!sameAddresses(fresh, ifs)) {
                ifs = std::move(fresh);
                // (New interfaces: joined as they come. The sockets themselves stay.)
                if (fd4 >= 0)
                    for (const Iface& i : ifs)
                        if (!i.six) {
                            ip_mreq m{};
                            m.imr_multiaddr.s_addr = htonl(0xE00000FB);
                            std::memcpy(&m.imr_interface, i.addr.data(), 4);
                            ::setsockopt(fd4, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
                        }
                if (wfd >= 0) joinWsd(wfd, ifs);
                if (wfd6 >= 0) joinWsd6(wfd6, ifs);
                if (lfd >= 0) joinLlmnr(lfd, ifs);
                if (lfd6 >= 0) joinLlmnr6(lfd6, ifs);
                announced = 0;
                next_announce = now;
            }
        }
        // Those asking our name too slowly: gone.
        std::erase_if(asks, [&](const HttpAsk& k) { if (now < k.until) return false; ::close(k.fd); return true; });
        std::vector<pollfd> p = {{fd4, POLLIN, 0}, {fd6, POLLIN, 0}, {wfd, POLLIN, 0}, {hfd, POLLIN, 0}, {lfd, POLLIN, 0}, {nfd, POLLIN, 0}, {lfd6, POLLIN, 0}, {wfd6, POLLIN, 0}};
        for (const HttpAsk& k : asks) p.push_back({k.fd, POLLIN, 0});
        if (::poll(p.data(), static_cast<nfds_t>(p.size()), 500) <= 0) continue;
        // WS-Discovery: a Probe or a Resolve, answered to whoever asked, with our address there;
        // over IPv4 and IPv6 (asked over both, under one MessageID: answered once).
        for (const size_t k : {size_t{2}, size_t{7}}) {
            if (p[k].fd < 0 || !(p[k].revents & POLLIN)) continue;
            sockaddr_storage from{};
            socklen_t len = sizeof from;
            const ssize_t n = ::recvfrom(p[k].fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
            const auto link = n > 0 ? linkOf(from, ifs) : std::nullopt;
            const auto asked = link ? wsd::readAsked({reinterpret_cast<const char*>(buf), static_cast<size_t>(n)}) : std::nullopt;
            const std::string a4 = link ? address4(ifs, *link) : "";
            if (asked && !a4.empty() && std::find(wsd_seen.begin(), wsd_seen.end(), asked->message_id) == wsd_seen.end()) {
                wsd_seen.push_back(asked->message_id);
                if (wsd_seen.size() > 32) wsd_seen.pop_front();
                const std::string out = wsd::answerUdp(wme, *asked, a4, newId(), ++wsd_number);
                if (!out.empty()) ::sendto(p[k].fd, out.data(), out.size(), 0, reinterpret_cast<sockaddr*>(&from), len);
            }
        }
        // Its name over HTTP: one Get each, from this computer's own links only.
        if (hfd >= 0 && (p[3].revents & POLLIN)) {
            sockaddr_storage from{};
            socklen_t len = sizeof from;
            const int c = ::accept4(hfd, reinterpret_cast<sockaddr*>(&from), &len, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (c >= 0) {
                if (asks.size() >= kMostHttp || !linkOf(from, ifs)) ::close(c);
                else asks.push_back({c, "", now + std::chrono::seconds(3)});
            }
        }
        // LLMNR: our bare name ("OSX", "osx"), answered to whoever asked, our address on their network.
        for (const size_t k : {size_t{4}, size_t{6}}) {   // (over IPv4, and IPv6)
            if (p[k].fd < 0 || !(p[k].revents & POLLIN)) continue;
            sockaddr_storage from{};
            socklen_t len = sizeof from;
            const ssize_t n = ::recvfrom(p[k].fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
            if (const auto link = n > 0 ? linkOf(from, ifs) : std::nullopt) {
                const auto out = mdns::llmnrAnswer(me(o, ifs, *link), {o.name, o.host}, buf, static_cast<size_t>(n));
                if (!out.empty()) ::sendto(p[k].fd, out.data(), out.size(), 0, reinterpret_cast<sockaddr*>(&from), len);
            }
        }
        // NetBIOS: a query for our Windows name, answered to whoever asked (their port: 137 itself,
        // or another for a single asker), with our address on their network.
        if (nfd >= 0 && (p[5].revents & POLLIN)) {
            sockaddr_storage from{};
            socklen_t len = sizeof from;
            const ssize_t n = ::recvfrom(nfd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
            const auto link = n > 0 ? linkOf(from, ifs) : std::nullopt;
            if (link) {
                const auto m = me(o, ifs, *link);
                if (!m.v4.empty()) {
                    const auto out = fbx::xserver::netbios::answer(o.name, m.v4[0], buf, static_cast<size_t>(n));
                    if (!out.empty()) ::sendto(nfd, out.data(), out.size(), 0, reinterpret_cast<sockaddr*>(&from), len);
                }
            }
        }
        for (size_t k = 8; k < p.size(); ++k) {
            if (!(p[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            auto it = std::find_if(asks.begin(), asks.end(), [&](const HttpAsk& a) { return a.fd == p[k].fd; });
            if (it == asks.end()) continue;
            const ssize_t n = ::recv(it->fd, buf, sizeof buf, 0);
            bool done = n <= 0;
            if (n > 0) {
                it->in.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
                const auto r = wsd::readRequest(it->in);
                if (r.broken) done = true;
                else if (r.complete) {
                    const auto asked = r.path == "/" + wme.id ? wsd::readAsked(r.body) : std::nullopt;
                    const std::string out = wsd::httpAnswer(asked ? wsd::getResponse(wme, *asked, newId()) : "");
                    (void)!::send(it->fd, out.data(), out.size(), 0);   // (small: it fits the socket's buffer)
                    done = true;
                }
            }
            if (done) { ::close(it->fd); asks.erase(it); }
        }
        for (size_t k = 0; k < 2; ++k) {
            const pollfd& one = p[k];
            if (one.fd < 0 || !(one.revents & POLLIN)) continue;
            sockaddr_storage from{};
            socklen_t len = sizeof from;
            const ssize_t n = ::recvfrom(one.fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
            if (n <= 0) continue;
            if (!probed) {   // (only listening, till the names are known to be free)
                const auto at = linkOf(from, ifs);
                if (!at) continue;
                // Another probing for the same name at once (§8.2): the lower waits a second.
                const mdns::Me now_me = me(o, ifs, *at);
                const bool lose = [&] {
                    for (const std::string& name : {mdns::hostName(now_me), mdns::instanceName(now_me)})
                        if (mdns::weLose(mdns::ourClaims(now_me, name), mdns::claimsIn(buf, static_cast<size_t>(n), name))) return true;
                    return false;
                }();
                if (lose) {
                    probes = 0;
                    next_probe = Clock::now() + std::chrono::seconds(1);
                    continue;
                }
                if (!mdns::taken(now_me, mdns::parseResponse(buf, static_cast<size_t>(n)))) continue;
                if (++tries > 20) {   // (taken twenty times over: kept as it is, and said)
                    probed = true;
                    next_announce = Clock::now();
                    continue;
                }
                const mdns::Me next = mdns::renamed(me(o, ifs, *at), o.name, o.host, tries);
                std::fprintf(stderr, "xannounce: %s.local is taken: %s.local\n", o.host_now.c_str(), next.host.c_str());
                o.shown = next.instance;
                o.host_now = next.host;
                probes = 0;
                next_probe = Clock::now() + (tries > 15 ? std::chrono::seconds(5) : std::chrono::seconds(0));   // (§8.1: slower after 15)
                continue;
            }
            const auto q = mdns::parseQuery(buf, static_cast<size_t>(n));
            // Someone else says they're us, after all (§9): probed again, and renamed if they
            // answer that too.
            if (!q && !o.loopback) {
                const auto at = linkOf(from, ifs);
                if (at && mdns::taken(me(o, ifs, *at), mdns::parseResponse(buf, static_cast<size_t>(n)))) {
                    std::fprintf(stderr, "xannounce: another says it's %s.local: asking again\n", o.host_now.c_str());
                    probed = false;
                    probes = 0;
                    announced = 0;
                    next_probe = Clock::now() + (tries > 15 ? std::chrono::seconds(5) : std::chrono::seconds(0));
                }
                continue;
            }
            const auto link = q ? linkOf(from, ifs) : std::nullopt;
            if (!link) continue;
            const uint16_t sport = from.ss_family == AF_INET ? ntohs(reinterpret_cast<sockaddr_in*>(&from)->sin_port)
                                                             : ntohs(reinterpret_cast<sockaddr_in6*>(&from)->sin6_port);
            const bool legacy = sport != o.mdns_port || o.loopback;
            const auto pkt = mdns::answer(me(o, ifs, *link), *q, legacy);
            if (pkt.empty()) continue;
            if (legacy) {
                ::sendto(one.fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&from), len);
                continue;
            }
            // (The same thing, multicast, at most once a second: §6.)
            const auto t = Clock::now();
            if (pkt == said_what && t - said < std::chrono::seconds(1)) continue;
            said = t;
            said_what = pkt;
            multicast(fd4, fd6, ifs, *link, o.mdns_port, pkt);
        }
    }
    if (!o.loopback)   // goodbye
        for (const unsigned at : indexes(ifs)) {
            multicast(fd4, fd6, ifs, at, o.mdns_port, mdns::announcement(me(o, ifs, at), true));
            if (hfd >= 0) {
                multicastWsd(wfd, ifs, at, o.wsd_port, wsd::bye(wme, newId(), ++wsd_number));
                multicastWsd6(wfd6, ifs, at, o.wsd_port, wsd::bye(wme, newId(), ++wsd_number));
            }
        }
    for (const HttpAsk& k : asks) ::close(k.fd);
    return 0;
}
