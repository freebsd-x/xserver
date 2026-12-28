#pragma once

#include "xserver/usb_list.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Ejecting a USB drive: what the root broker (xsessiond) reads to find the disks
// of one USB device, what is mounted from them, and whether anything else uses
// them. Pure, so every refusal can be tested without a drive or root.
//
// The rules:
//   • only disks on that device's own umass controller: an internal disk is
//     never on one, so it can't be named at all;
//   • only filesystems in a place for removable ones are unmounted (mayUnmount),
//     never by force: one that's in use stays, and so does the drive;
//   • after that the disk must be completely unused (idleMode): a ZFS pool,
//     swap, an encrypted volume or a program reading the disk all keep it open.
namespace fbx::xserver::usbeject {

// "<bus>.<address>", as in ugen0.4: the verb's argument.
inline bool parseAddress(std::string_view arg, uint32_t& bus, uint32_t& addr) {
    const size_t dot = arg.find('.');
    if (dot == std::string_view::npos) return false;
    auto number = [](std::string_view s, uint32_t max, uint32_t& out) {
        if (s.empty() || s.size() > 3 || (s.size() > 1 && s[0] == '0')) return false;
        out = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
            out = out * 10 + static_cast<uint32_t>(c - '0');
        }
        return out <= max;
    };
    // Address 1 is the bus's own root hub; a USB address is at most 127.
    return number(arg.substr(0, dot), 255, bus) && number(arg.substr(dot + 1), 127, addr) && addr >= 2;
}

// Is this umass instance (its dev.umass.N.%location) on ugen<bus>.<addr>?
inline bool locationIs(std::string_view location, uint32_t bus, uint32_t addr) {
    const std::string want = "ugen=ugen" + std::to_string(bus) + "." + std::to_string(addr);
    const size_t p = location.find(want);
    if (p == std::string_view::npos || (p > 0 && location[p - 1] != ' ')) return false;
    const size_t end = p + want.size();
    return end == location.size() || location[end] == ' ' || location[end] == '\n';
}

inline bool diskName(std::string_view s) {
    if (s.size() < 3 || s.size() > 6 || (s.substr(0, 2) != "da" && s.substr(0, 2) != "cd")) return false;
    for (char c : s.substr(2)) if (c < '0' || c > '9') return false;
    return true;
}

// `camcontrol devlist -v` → the disks (da3, cd0) on umass-sim<unit>:
//   scbus3 on umass-sim0 bus 0:
//   <SanDisk Ultra 1.00>   at scbus3 target 0 lun 0 (da0,pass2)
//   <>                     at scbus3 target -1 lun ffffffff ()
inline std::vector<std::string> disksOn(std::string_view devlist, uint32_t unit) {
    std::vector<std::string> disks;
    const std::string sim = " on umass-sim" + std::to_string(unit) + " bus ";
    bool ours = false;
    usb::detail::forEachLine(devlist, [&](std::string_view line) {
        if (line.substr(0, 5) == "scbus") {
            ours = line.find(sim) != std::string_view::npos;
            return;
        }
        if (!ours || line.empty() || line[0] != '<') return;
        const size_t open = line.rfind('('), close = line.rfind(')');
        if (open == std::string_view::npos || close == std::string_view::npos || close < open) return;
        std::string_view names = line.substr(open + 1, close - open - 1);
        while (!names.empty()) {
            const size_t comma = names.find(',');
            const std::string_view n = names.substr(0, comma);
            if (diskName(n)) disks.emplace_back(n);
            if (comma == std::string_view::npos) break;
            names.remove_prefix(comma + 1);
        }
    });
    return disks;
}

// The same → every disk on USB, whichever drive it's of.
inline std::vector<std::string> usbDisks(std::string_view devlist) {
    std::vector<std::string> all;
    for (uint32_t unit = 0; unit < 64; ++unit)
        for (auto& d : disksOn(devlist, unit)) all.push_back(std::move(d));
    return all;
}

// kern.geom.conftxt → the disk and everything made from it: its partitions and
// the labels a filesystem may be mounted by (da0, da0s1, msdosfs/STICK):
//   0 DISK da0 31457280 512 hd 255 sc 63
//   1 PART da0s1 ...
//   2 LABEL msdosfs/STICK ...
inline std::vector<std::string> providersOf(std::string_view conftxt, std::string_view disk) {
    std::vector<std::string> names;
    bool ours = false;
    usb::detail::forEachLine(conftxt, [&](std::string_view line) {
        size_t a = line.find(' ');
        if (a == std::string_view::npos) return;
        size_t b = line.find(' ', a + 1);
        if (b == std::string_view::npos) return;
        size_t c = line.find(' ', b + 1);
        const std::string_view name = line.substr(b + 1, (c == std::string_view::npos ? line.size() : c) - b - 1);
        if (line.substr(0, a) == "0") ours = name == disk;
        if (ours && !name.empty()) names.emplace_back(name);
    });
    return names;
}

// `geom disk list da0`: "   Mode: r0w0e0" means nothing has the disk, or
// anything on it, open. No answer counts as in use.
inline bool idleMode(std::string_view geom_disk_list) {
    bool idle = false, seen = false;
    usb::detail::forEachLine(geom_disk_list, [&](std::string_view line) {
        const size_t p = line.find("Mode: ");
        if (p == std::string_view::npos) return;
        const bool this_idle = line.substr(p + 6) == "r0w0e0";
        idle = seen ? idle && this_idle : this_idle;
        seen = true;
    });
    return seen && idle;
}

// May a filesystem mounted at `where` be unmounted to eject its drive? In the
// places for removable media, or if the person asking mounted it themselves.
inline bool mayUnmount(std::string_view where, uint32_t mounted_by, uint32_t asking) {
    if (asking != 0 && mounted_by == asking) return true;
    return where == "/mnt" || where.substr(0, 5) == "/mnt/" || where.substr(0, 7) == "/media/";
}

// Is `where` the folder that disk.mount made for it (/media/da0s1 for /dev/da0s1)? That one goes
// with it, once it's empty; a folder somebody else made stays.
inline bool ownFolder(std::string_view where, std::string_view from) {
    if (from.substr(0, 5) != "/dev/" || where.substr(0, 7) != "/media/") return false;
    const std::string_view name = from.substr(5);
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string_view::npos && where.substr(7) == name;
}

}  // namespace fbx::xserver::usbeject
