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
//   • it's mounted in /media under its own name: nobody picks the place;
//   • a whole disk is erased, and made one partition, only when it's asked for as that
//     (disk.erase), and only when nothing at all on it is open or mounted.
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
    bool other = false;                // locateDisk: something on it is neither a partition nor a label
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
            // (Any of those right on it: a label of the disk's own, diskid/DISK-…, may come first.)
            bool parent = false;
            for (size_t j = k + 1; j < end && all[j].rank > all[k].rank; ++j)
                parent = parent || (all[j].rank == all[k].rank + 1 && all[j].cls == "PART");
            if (parent && deviceName(all[k].name)) p.tables.push_back(all[k].name);   // (not the label's: the same table again)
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

// The whole of a disk, whatever partitions it has. Not to be erased with something on it that
// isn't a partition or a label (an encrypted volume, a mirror): that's the system's to undo.
inline Place locateDisk(std::string_view conftxt, std::string_view disk) {
    const auto all = providers(conftxt);
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].rank != 0 || all[i].cls != "DISK" || all[i].name != disk || !deviceName(disk)) continue;
        Place p;
        p.disk = all[i].name;
        for (size_t k = i; k < all.size() && (k == i || all[k].rank > 0); ++k) {
            p.other = p.other || (k != i && all[k].cls != "PART" && all[k].cls != "LABEL");
            p.names.push_back(all[k].name);
            p.under[all[k].name];
            if (k > i && all[k].cls == "PART") {               // (what it's right on has a table)
                size_t on = k;
                while (all[on].rank >= all[k].rank) --on;
                if (deviceName(all[on].name) && (p.tables.empty() || p.tables.back() != all[on].name)) p.tables.push_back(all[on].name);
            }
        }
        return p;
    }
    return {};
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

// May all of a disk (locateDisk) be erased? Everything on it has to be known and unused.
inline May mayErase(const Place& p, const std::map<std::string, bool>& modes, const std::vector<Mounted>& mounts, uint32_t asking) {
    if (p.disk.empty()) return May::NoSuchPartition;
    if (p.other) return May::SystemDisk;
    bool open = false;
    for (const auto& m : mounts) {
        if (p.under.find(m.from) == p.under.end()) continue;
        if (!usbeject::mayUnmount(m.on, m.by, asking)) return May::SystemDisk;
        open = true;
    }
    if (open) return May::InUse;
    for (const auto& name : p.names)                            // (labels aren't told of)
        if (deviceName(name) && modes.find(name) == modes.end()) return May::SystemDisk;
    for (const auto& [name, quiet] : modes) if (!quiet) return May::SystemDisk;
    return May::Yes;
}

// How a disk is divided anew: what `gpart` is told, and what its one partition is called. An
// old-style table, which cameras and TVs read, up to the 2^32 sectors that can count. XTFS always
// in a new-style one (GPT) with its own type: Windows gives a letter to what might be its own, and
// asks to format it.
struct Division { const char *scheme, *type, *ending; };
inline Division divide(std::string_view fs, uint64_t bytes, uint32_t sector) noexcept {
    const bool old = sector != 0 && bytes / sector <= 0xFFFFFFFFu;
    if (fs == "ufs")  return old ? Division{"mbr", "freebsd", "s1"} : Division{"gpt", "freebsd-ufs", "p1"};
    if (fs == "xtfs") return {"gpt", "!f355a792-b5bb-4611-9349-884e4cbbdacb", "p1"};
    return old ? Division{"mbr", "fat32lba", "s1"} : Division{"gpt", "ms-basic-data", "p1"};
}

// XTFS (kernel/xtfs), which fstyp doesn't know: one of its two superblocks, at 4 KB and at 8 MB,
// begins with this. Asked only when fstyp knows of nothing there: a later format may have left one.
inline constexpr size_t kXtfsAt[] = {4096, 2048 * 4096};
inline bool xtfsSuper(std::string_view block) noexcept {
    return block.substr(0, 8) == std::string_view("XTFSv1\0\0", 8);
}

inline uint32_t crc32c(std::string_view bytes) noexcept {
    uint32_t c = ~0u;
    for (const char b : bytes) {
        c ^= static_cast<unsigned char>(b);
        for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0x82F63B78u : 0u);
    }
    return ~c;
}

// A volume's name to show: UTF-8 or nothing (it's whoever's stick), without control characters,
// and cut to 63 bytes between two characters.
inline std::string volumeName(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (n == 0 || i + n > s.size()) return {};
        uint32_t code = n == 1 ? c : c & (0x7Fu >> n);
        for (size_t k = 1; k < n; ++k) {
            const auto m = static_cast<unsigned char>(s[i + k]);
            if ((m & 0xC0) != 0x80) return {};
            code = code << 6 | (m & 0x3Fu);
        }
        if ((n == 3 && code < 0x800) || (n == 4 && (code < 0x10000 || code > 0x10FFFF)) || (code >= 0xD800 && code < 0xE000)) return {};
        if (out.size() + n > 63) break;
        if (code < 0x20 || (code >= 0x7F && code < 0xA0)) out += ' ';
        else out += s.substr(i, n);
        i += n;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(0, 1);
    return out;
}

// The name of the XTFS volume whose two superblocks these are (kernel/xtfs, docs/xtfs.md): the
// valid one's with the higher generation. Block 1's are odd ones, block 2048's even.
inline std::string xtfsName(std::string_view first, std::string_view second) {
    uint64_t newest = 0;
    std::string_view name;
    for (const auto& [block, odd] : {std::pair{first, 1u}, std::pair{second, 0u}}) {
        if (block.size() != 4096 || !xtfsSuper(block)) continue;
        const auto number = [&](size_t at, size_t n) {
            uint64_t v = 0;
            for (size_t i = n; i-- > 0;) v = v << 8 | static_cast<unsigned char>(block[at + i]);
            return v;
        };
        std::string sum(block);
        sum.replace(8, 4, 4, '\0');                             // (counted with its own four bytes as 0)
        const uint64_t generation = number(16, 8);
        if (number(8, 4) != crc32c(sum) || number(12, 4) != 4096 || generation % 2 != odd || generation <= newest) continue;
        newest = generation;
        name = block.substr(96, 64);
    }
    return volumeName(name.substr(0, name.find('\0')));
}

// Where disk.name leaves a partition's name, for anyone to read: root's folder. Beside it, as
// "<partition>.type", what it's formatted as (file_systems.h).
inline constexpr const char* kNamesFolder = "/var/run/freebsdx-names";
inline constexpr const char* kTypeEnding = ".type";

// What it's formatted as, told apart further than fstyp(8) does. `fstyp`: its word, "" where it knows
// none; `head`: the first 4096 bytes; `xtfs`: there is an XTFS volume. "" when it can't be said.
inline std::string formattedAs(std::string_view fstyp, std::string_view head, bool xtfs) {
    const auto number = [&](size_t at, size_t n) {
        uint32_t v = 0;
        for (size_t i = n; i-- > 0;) v = v << 8 | (at + i < head.size() ? static_cast<unsigned char>(head[at + i]) : 0u);
        return v;
    };
    if (fstyp == "msdosfs") {
        // By how many clusters it has, as its own specification has it.
        const uint32_t sector = number(11, 2), cluster = number(13, 1), entries = number(17, 2);
        const uint32_t table = number(22, 2);
        if (head.size() < 512 || sector == 0 || cluster == 0) return "msdosfs";
        if (table == 0) return "fat32";
        const uint64_t all = number(19, 2) ? number(19, 2) : number(32, 4);
        const uint64_t before = number(14, 2) + uint64_t{number(16, 1)} * table + (uint64_t{entries} * 32 + sector - 1) / sector;
        return all <= before ? "msdosfs" : (all - before) / cluster < 4085 ? "fat12" : "fat16";
    }
    if (fstyp == "ext2fs") {
        // Its superblock is at 1024: a journal makes it ext3, and any of what came later ext4.
        if (head.size() < 2048 || number(1024 + 56, 2) != 0xEF53) return "ext2fs";
        const uint32_t may = number(1024 + 92, 4), must = number(1024 + 96, 4), to_write = number(1024 + 100, 4);
        if ((must & ~0x1Fu) != 0 || (to_write & ~0x7u) != 0) return "ext4";
        return may & 0x4u ? "ext3" : "ext2";
    }
    if (!fstyp.empty()) {
        const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
        for (const char c : fstyp) if (!letter(c)) return {};
        return fstyp.size() < 16 ? std::string(fstyp) : std::string{};
    }
    if (xtfs) return "xtfs";
    if (head.size() < 4096) return {};
    for (const char c : head) if (c != 0) return {};             // (something, that nobody here knows)
    return "none";
}

// The key in a "<partition>.type" file, if it is one.
inline std::string typeKey(std::string_view s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.remove_suffix(1);
    if (s.size() >= 16) return {};
    for (const char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return {};
    return std::string(s);
}

// The cluster size to ask newfs_msdos for, in bytes; 0: its own choice. FAT32 has 65,525 clusters or
// more, and those it picks (32 KB, or 16 up to 1 GB) are too few on a stick of about 2 GB or less,
// which it then refuses. 4 KB is what Windows takes there, and less on the smallest.
inline uint32_t fat32Cluster(uint64_t bytes, uint32_t sector) noexcept {
    constexpr uint64_t kEnough = 66000;                         // (and some for what isn't clusters)
    if (bytes / (32768 + 8) >= kEnough) return 0;               // (8: a cluster's place in the two tables)
    uint32_t c = 4096;
    while (c > 512 && c > sector && bytes / (c + 8) < kEnough) c /= 2;
    return c < sector ? sector : c;
}

// "<partition>:<ufs|fat32|xtfs>:<label>", the label optional: letters, digits, '_' and '-'.
struct Format { std::string dev, fs, label; };
inline bool parseFormat(std::string_view arg, Format& f) {
    const size_t a = arg.find(':');
    if (a == std::string_view::npos) return false;
    const size_t b = arg.find(':', a + 1);
    if (b == std::string_view::npos) return false;
    f.dev = arg.substr(0, a);
    f.fs = arg.substr(a + 1, b - a - 1);
    f.label = arg.substr(b + 1);
    if (!deviceName(f.dev) || (f.fs != "ufs" && f.fs != "fat32" && f.fs != "xtfs") || f.label.size() > 11) return false;
    for (size_t i = 0; i < f.label.size(); ++i) {
        const char c = f.label[i];
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && (i == 0 || (c != '_' && c != '-'))) return false;
    }
    return true;
}

// The encrypted partition (GELI) under a pool, "nda0p4", from `zpool list -vHP <pool>`; "" when
// there's none, or the pool is on several (one password would then not be all of it).
inline std::string encryptedUnder(std::string_view listed) {
    constexpr std::string_view kDev = "/dev/", kEli = ".eli";
    std::string found;
    int disks = 0;
    while (!listed.empty()) {
        const auto nl = listed.find('\n');
        std::string_view line = listed.substr(0, nl);
        listed = nl == std::string_view::npos ? std::string_view{} : listed.substr(nl + 1);
        while (!line.empty() && (line.front() == '\t' || line.front() == ' ')) line.remove_prefix(1);
        line = line.substr(0, line.find('\t'));
        if (!line.starts_with(kDev)) continue;
        ++disks;
        line.remove_prefix(kDev.size());
        if (line.ends_with(kEli) && deviceName(line.substr(0, line.size() - kEli.size()))) found = line.substr(0, line.size() - kEli.size());
    }
    return disks == 1 ? found : "";
}

}  // namespace fbx::xserver::diskops
