#pragma once

#include "xserver/usb_eject.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

// Mounting, unmounting and formatting a partition for Disk Manager: what the root
// broker (xsessiond) reads to tell what it may touch. Pure, so every refusal can be
// tested without a disk or root.
//
// The rules:
//   • only a partition, or a disk with nothing on it made into one, by its own name
//     (da0s1), never a path;
//   • not on a disk the system uses: one with something open on it that isn't a
//     filesystem in a place for removable ones (swap, a ZFS pool, an encrypted volume,
//     a program reading it), whichever partition was asked for;
//   • and the partition itself completely unused;
//   • it's mounted in /media under its own name: nobody picks the place.
namespace fbx::xserver::diskops {

// A GEOM provider's name as used here: "da0", "nda1p2", "ada0s1a". No '/', so no label and
// no path.
inline bool deviceName(std::string_view s) noexcept {
    if (s.size() < 3 || s.size() > 16 || s[0] < 'a' || s[0] > 'z') return false;
    bool digit = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') digit = true;
        else if (c < 'a' || c > 'z') return false;
    }
    return digit;
}

struct Provider { int rank = 0; std::string cls, name; };

// kern.geom.conftxt, a line each: "<rank> <class> <name> …", a child under its parent.
inline std::vector<Provider> providers(std::string_view conftxt) {
    std::vector<Provider> out;
    usb::detail::forEachLine(conftxt, [&](std::string_view line) {
        const size_t a = line.find(' ');
        if (a == 0 || a > 2 || a == std::string_view::npos) return;
        const size_t b = line.find(' ', a + 1);
        if (b == std::string_view::npos) return;
        const size_t c = line.find(' ', b + 1);
        Provider p;
        for (char ch : line.substr(0, a)) {
            if (ch < '0' || ch > '9') return;
            p.rank = p.rank * 10 + (ch - '0');
        }
        p.cls  = line.substr(a + 1, b - a - 1);
        p.name = line.substr(b + 1, (c == std::string_view::npos ? line.size() : c) - b - 1);
        if (!p.name.empty()) out.push_back(std::move(p));
    });
    return out;
}

struct Place {
    std::string disk;                  // the disk it's on; empty: there's no such partition
    std::vector<std::string> names;    // itself, and the labels made from it
    std::map<std::string, std::vector<std::string>> under;   // everything on the disk, and what each has on it, itself included
    std::vector<std::string> tables;   // what has partitions of its own (the disk, a slice)
};

inline Place locate(std::string_view conftxt, std::string_view dev) {
    const auto all = providers(conftxt);
    Place found;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].rank != 0 || all[i].cls != "DISK") continue;
        Place p;
        bool here = false;
        size_t end = i + 1;
        while (end < all.size() && all[end].rank > 0) ++end;
        for (size_t k = i; k < end; ++k) {
            auto& mine = p.under[all[k].name];
            mine.push_back(all[k].name);
            for (size_t j = k + 1; j < end && all[j].rank > all[k].rank; ++j) mine.push_back(all[j].name);
            const bool parent = k + 1 < end && all[k + 1].rank > all[k].rank && all[k + 1].cls == "PART";
            if (parent) p.tables.push_back(all[k].name);
            if (all[k].name != dev || here) continue;
            // Itself divided further, or not a partition (a label, an encrypted volume).
            bool divided = false;
            for (size_t j = k + 1; j < end && all[j].rank > all[k].rank; ++j) divided = divided || all[j].cls != "LABEL";
            if (divided || (all[k].cls != "PART" && all[k].cls != "DISK")) return {};
            here = true;
            p.names.push_back(all[k].name);
            for (size_t j = k + 1; j < end && all[j].rank > all[k].rank; ++j) p.names.push_back(all[j].name);
        }
        if (here) { p.disk = all[i].name; found = p; break; }
    }
    return found;
}

// `geom part list da0` / `geom disk list da0`: each provider's and consumer's "Mode:",
// true where nothing has it open.
inline std::map<std::string, bool> idle(std::string_view listing) {
    std::map<std::string, bool> out;
    std::string name;
    usb::detail::forEachLine(listing, [&](std::string_view line) {
        if (const size_t p = line.find(". Name: "); p != std::string_view::npos) { name = line.substr(p + 8); return; }
        const size_t p = line.find("Mode: ");
        if (p == std::string_view::npos || name.empty()) return;
        const bool now = line.substr(p + 6) == "r0w0e0";
        auto [it, fresh] = out.try_emplace(name, now);
        if (!fresh) it->second = it->second && now;
    });
    return out;
}

struct Mounted { std::string from, on; uint32_t by = 0; };   // from: without /dev/

enum class May { Yes, NoSuchPartition, SystemDisk, InUse };

// May `dev` be mounted or formatted? `modes`: idle() of the disk and each of its tables.
inline May mayUse(const Place& p, std::string_view dev, const std::map<std::string, bool>& modes,
                  const std::vector<Mounted>& mounts, uint32_t asking) {
    if (p.disk.empty()) return May::NoSuchPartition;
    auto has = [](const std::vector<std::string>& v, const std::string& s) {
        for (const auto& x : v) if (x == s) return true;
        return false;
    };
    bool itself = false;
    std::vector<std::string> mounted;        // on this disk, all in places for removable ones
    for (const auto& m : mounts) {
        if (p.under.find(m.from) == p.under.end()) continue;
        if (!usbeject::mayUnmount(m.on, m.by, asking)) return May::SystemDisk;
        itself = itself || has(p.names, m.from);
        mounted.push_back(m.from);
    }
    // Not told about the disk itself: nothing is known, so nothing is touched.
    if (modes.find(p.disk) == modes.end()) return May::SystemDisk;
    const auto self = modes.find(std::string(dev));
    if (self == modes.end()) return May::SystemDisk;
    // Whatever is open must be so because of one of those mounts (what a mounted partition
    // is on is open with it), or be `dev`, which is answered for below.
    for (const auto& [name, quiet] : modes) {
        if (quiet || name == dev) continue;
        const auto on_it = p.under.find(name);
        if (on_it == p.under.end()) return May::SystemDisk;
        bool ok = !self->second && has(on_it->second, self->first);
        for (const auto& m : mounted) ok = ok || has(on_it->second, m);
        if (!ok) return May::SystemDisk;
    }
    if (itself) return May::InUse;
    return self->second ? May::Yes : May::InUse;
}

// "<partition>:<ufs|fat32>:<label>", the label optional: letters, digits, '_' and '-'.
struct Format { std::string dev, fs, label; };
inline bool parseFormat(std::string_view arg, Format& f) {
    const size_t a = arg.find(':');
    if (a == std::string_view::npos) return false;
    const size_t b = arg.find(':', a + 1);
    if (b == std::string_view::npos) return false;
    f.dev = arg.substr(0, a);
    f.fs = arg.substr(a + 1, b - a - 1);
    f.label = arg.substr(b + 1);
    if (!deviceName(f.dev) || (f.fs != "ufs" && f.fs != "fat32") || f.label.size() > 11) return false;
    for (size_t i = 0; i < f.label.size(); ++i) {
        const char c = f.label[i];
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && (i == 0 || (c != '_' && c != '-'))) return false;
    }
    return true;
}

}  // namespace fbx::xserver::diskops
