#pragma once

#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include <sys/param.h>
#include <sys/devicestat.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <net/if.h>

// What the processor, memory, disks and network are doing, from the kernel's own
// counters. Include only from a .cc (it makes system calls).
namespace fbx::xserver::load {

template <typename T>
inline T number(const char* name) noexcept {
    T v{};
    size_t n = sizeof(v);
    return ::sysctlbyname(name, &v, &n, nullptr, 0) == 0 && n == sizeof(v) ? v : T{};
}

struct Pair { uint64_t a = 0, b = 0; };

// Ticks busy, and all of them.
inline Pair processor() noexcept {
    long t[CPUSTATES] = {};
    size_t n = sizeof(t);
    if (::sysctlbyname("kern.cp_time", t, &n, nullptr, 0) != 0) return {};
    uint64_t all = 0;
    for (long v : t) all += static_cast<uint64_t>(v);
    return {all - static_cast<uint64_t>(t[CP_IDLE]), all};
}

// Bytes in use, and all there are. Files kept in memory until something else wants
// the room (also ZFS's) aren't in use.
inline Pair memory() noexcept {
    const uint64_t page = static_cast<uint64_t>(::getpagesize());
    const auto pages = [&](const char* name) { return number<u_int>(name) * page; };
    const uint64_t all = pages("vm.stats.vm.v_page_count"), cached = number<uint64_t>("kstat.zfs.misc.arcstats.size");
    uint64_t used = pages("vm.stats.vm.v_active_count") + pages("vm.stats.vm.v_laundry_count") + pages("vm.stats.vm.v_wire_count");
    used = used > cached ? used - cached : 0;
    return {used < all ? used : all, all};
}

// Bytes read from the disks, and written to them.
inline Pair disks() {
    for (int tries = 0; tries < 3; ++tries) {
        size_t n = 0;
        if (::sysctlbyname("kern.devstat.all", nullptr, &n, nullptr, 0) != 0) return {};
        std::vector<char> raw(n + 4 * sizeof(devstat));
        n = raw.size();
        if (::sysctlbyname("kern.devstat.all", raw.data(), &n, nullptr, 0) != 0) continue;     // (one was just plugged in)
        Pair sum;
        for (size_t at = sizeof(long); at + sizeof(devstat) <= n; at += sizeof(devstat)) {     // after the list's number
            devstat d;
            std::memcpy(&d, raw.data() + at, sizeof(d));
            if ((d.device_type & DEVSTAT_TYPE_PASS) || (d.device_type & DEVSTAT_TYPE_MASK) != DEVSTAT_TYPE_DIRECT) continue;
            if (std::string_view(d.device_name, ::strnlen(d.device_name, sizeof(d.device_name))) == "md") continue;   // a file, on a disk itself
            sum.a += d.bytes[DEVSTAT_READ];
            sum.b += d.bytes[DEVSTAT_WRITE];
        }
        return sum;
    }
    return {};
}

// Not what goes over another one as well (a VPN, a bridge), nor the computer to itself.
inline bool isCard(std::string_view name, unsigned flags) noexcept {
    if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) return false;
    for (std::string_view no : {"tailscale", "tun", "tap", "wg", "bridge", "lagg", "vlan", "epair", "vnet", "vm-", "gif", "gre", "ipsec", "pflog", "enc"})
        if (name.starts_with(no)) return false;
    return true;
}

// Bytes come in over the network, and gone out.
inline Pair network() noexcept {
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return {};
    Pair sum;
    for (const ifaddrs* i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK || !i->ifa_data || !isCard(i->ifa_name, i->ifa_flags)) continue;
        if_data d;
        std::memcpy(&d, i->ifa_data, sizeof(d));
        sum.a += d.ifi_ibytes;
        sum.b += d.ifi_obytes;
    }
    ::freeifaddrs(all);
    return sum;
}

}  // namespace fbx::xserver::load
