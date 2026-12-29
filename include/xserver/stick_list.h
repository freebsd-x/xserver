#pragma once

#include "xserver/usb_eject.h"
#include "xserver/usb_list.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// USB sticks and memory cards, out of the kernel's list of disks (kern.geom.conftxt, which
// anyone may read). Pure: tested with lists of made-up ones.
namespace fbx::xserver::sticks {

struct Volume {
    std::string dev, disk;              // "da0s1", "da0"
    std::string label;                  // its own name; empty: it has none
    std::vector<std::string> names;     // what a mount of it may be from: dev, "msdosfs/HOLIDAY"
    uint64_t    bytes = 0;
    bool        card = false;
    uint32_t    media = 0;                // a phone (2) or camera (3): usb_media.h; its dev is "usb1.8"
    std::string address;                  // and its USB address, "1.8"
    std::string type;                     // what it's formatted as (shared/file_systems.h); empty: not known
    bool operator==(const Volume&) const = default;
};

// "da0" → a USB disk; "mmcsd0" → a card. Not "mmcsd0boot0", and no internal disk's name.
inline bool diskOf(std::string_view name, bool& card) {
    const bool usb = name.starts_with("da"), mmc = name.starts_with("mmcsd");
    if (!usb && !mmc) return false;
    const std::string_view n = name.substr(usb ? 2 : 5);
    card = mmc;
    return !n.empty() && n.size() <= 3 && std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// A label as GEOM writes it: a blank is "%20".
inline std::string labelText(std::string_view s) {
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
            out += static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2]));
            i += 2;
        } else out += s[i];
    }
    for (char& c : out) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// A GEOM label that is a file system's own name ("msdosfs/HOLIDAY" → HOLIDAY), not the
// partition's number or its place in the table; else "".
inline std::string fileSystemName(std::string_view label) {
    const size_t slash = label.find('/');
    if (slash == std::string_view::npos) return {};
    const std::string_view kind = label.substr(0, slash);
    if (kind != "msdosfs" && kind != "ufs" && kind != "iso9660" && kind != "ext2fs" && kind != "ntfs") return {};
    return labelText(label.substr(slash + 1));
}

// What the file system on `dev` (any disk's partition) is called; "" where GEOM knows no name.
inline std::string nameOn(std::string_view conftxt, std::string_view dev) {
    std::string name;
    int at = -1;                                                   // dev's own rank, while below it
    bool done = false;
    usb::detail::forEachLine(conftxt, [&](std::string_view s) {
        std::string_view w[3];
        for (auto& x : w) {
            const size_t end = std::min(s.find(' '), s.size());
            x = s.substr(0, end);
            s.remove_prefix(std::min(end + 1, s.size()));
        }
        if (done || w[0].empty() || w[0].size() > 2 || w[2].empty()) return;
        int rank = 0;
        for (char c : w[0]) { if (c < '0' || c > '9') return; rank = rank * 10 + (c - '0'); }
        if (at < 0) { if (w[2] == dev && (w[1] == "PART" || w[1] == "DISK")) at = rank; return; }
        if (rank <= at) { done = true; return; }
        if (rank == at + 1 && w[1] == "LABEL" && name.empty()) name = fileSystemName(w[2]);
    });
    return name;
}

// The partition (or whole disk) that a name of GEOM's stands for: "gpt/efiboot0" is nda0p1's.
// Itself where it's no such name.
inline std::string deviceOfLabel(std::string_view conftxt, std::string_view name) {
    std::string under[100], found;                                 // the last one seen of each rank
    usb::detail::forEachLine(conftxt, [&](std::string_view s) {
        std::string_view w[3];
        for (auto& x : w) {
            const size_t end = std::min(s.find(' '), s.size());
            x = s.substr(0, end);
            s.remove_prefix(std::min(end + 1, s.size()));
        }
        if (!found.empty() || w[0].empty() || w[0].size() > 2 || w[2].empty()) return;
        size_t rank = 0;
        for (char c : w[0]) { if (c < '0' || c > '9') return; rank = rank * 10 + static_cast<size_t>(c - '0'); }
        under[rank] = w[1] == "PART" || w[1] == "DISK" ? std::string(w[2]) : rank > 0 ? under[rank - 1] : std::string();
        if (w[1] == "LABEL" && w[2] == name && rank > 0) found = under[rank - 1];
    });
    return found.empty() ? std::string(name) : found;
}

// How big a disk or partition is, in bytes; 0 where GEOM doesn't list it.
inline uint64_t sizeOn(std::string_view conftxt, std::string_view dev) {
    uint64_t bytes = 0;
    usb::detail::forEachLine(conftxt, [&](std::string_view s) {
        std::string_view w[4];                                     // rank, class, name, bytes
        for (auto& x : w) {
            const size_t end = std::min(s.find(' '), s.size());
            x = s.substr(0, end);
            s.remove_prefix(std::min(end + 1, s.size()));
        }
        if (bytes || w[2] != dev || (w[1] != "PART" && w[1] != "DISK") || w[3].empty() || w[3].size() > 19) return;
        uint64_t n = 0;
        for (char c : w[3]) { if (c < '0' || c > '9') return; n = n * 10 + static_cast<uint64_t>(c - '0'); }
        bytes = n;
    });
    return bytes;
}

// What can be opened on each stick and card; not the system's own disks.
inline std::vector<Volume> volumes(std::string_view conftxt, bool usb_disks) {
    struct Line { int rank = 0; std::string cls, name, type; uint64_t bytes = 0; };
    std::vector<Line> all;
    usb::detail::forEachLine(conftxt, [&](std::string_view s) {
        std::vector<std::string> w;
        while (!s.empty()) {
            const size_t end = std::min(s.find(' '), s.size());
            if (end) w.emplace_back(s.substr(0, end));
            s.remove_prefix(std::min(end + 1, s.size()));
        }
        if (w.size() < 4 || w[0].size() > 2) return;
        const auto number = [](const std::string& t) {
            uint64_t n = 0;
            for (char c : t) { if (c < '0' || c > '9' || n > UINT64_MAX / 11) return uint64_t{0}; n = n * 10 + static_cast<uint64_t>(c - '0'); }
            return n;
        };
        Line l{static_cast<int>(number(w[0])), w[1], w[2], {}, number(w[3])};
        for (size_t i = 5; i + 1 < w.size(); i += 2) if (w[i] == "ty") l.type = w[i + 1];
        all.push_back(std::move(l));
    });

    std::vector<Volume> out;
    for (size_t i = 0; i < all.size(); ++i) {
        bool card = false;
        if (all[i].rank != 0 || all[i].cls != "DISK" || !diskOf(all[i].name, card) || (!card && !usb_disks) || all[i].bytes == 0) continue;
        size_t end = i + 1;
        while (end < all.size() && all[end].rank > 0) ++end;
        // A computer that starts from its memory card: that one isn't to be taken out.
        bool system = false;
        for (size_t k = i + 1; k < end; ++k)
            system |= all[k].type == "freebsd-zfs" || all[k].type == "freebsd-swap" || all[k].type == "freebsd-boot" || all[k].cls == "ELI" || all[k].cls == "MIRROR";
        if (system) continue;
        for (size_t k = i; k < end; ++k) {
            if (all[k].cls != "DISK" && all[k].cls != "PART") continue;
            if (all[k].name.find('/') != std::string::npos) continue;   // (the same partition again, by the disk's label)
            Volume v{all[k].name, all[i].name, {}, {all[k].name}, all[k].bytes, card};
            bool divided = false;
            for (size_t j = k + 1; j < end && all[j].rank > all[k].rank; ++j) {
                if (all[j].cls != "LABEL") { divided = true; break; }
                v.names.push_back(all[j].name);
                if (v.label.empty()) v.label = fileSystemName(all[j].name);
            }
            static constexpr std::string_view kNot[] = {"efi", "ms-reserved", "bios-boot", "linux-swap", "linux-lvm", "linux-raid", "apple-boot"};
            if (divided || std::find(std::begin(kNot), std::end(kNot), all[k].type) != std::end(kNot)) continue;
            out.push_back(std::move(v));
        }
    }
    return out;
}

inline std::string sizeText(uint64_t bytes) {                   // as it's written on the stick
    char b[32];
    const double gb = static_cast<double>(bytes) / 1e9;
    if (gb >= 1000) std::snprintf(b, sizeof(b), "%.1f TB", gb / 1000);
    else if (gb >= 10) std::snprintf(b, sizeof(b), "%.0f GB", gb);
    else if (gb >= 1) std::snprintf(b, sizeof(b), "%.1f GB", gb);
    else std::snprintf(b, sizeof(b), "%.0f MB", static_cast<double>(bytes) / 1e6);
    return b;
}
inline std::string nameOf(const Volume& v) {
    if (v.media) return !v.label.empty() ? v.label : v.media == 3 ? "Camera" : "Phone";
    return !v.label.empty() ? v.label : sizeText(v.bytes) + (v.card ? " memory card" : " USB stick");
}

// "… devaddr=4 interface=0 ugen=ugen0.4" → "0.4", as usb.eject is told; else "".
inline std::string addressOf(std::string_view location) {
    const size_t p = location.find("ugen=ugen");
    if (p == std::string_view::npos) return {};
    std::string_view a = location.substr(p + 9);
    a = a.substr(0, a.find_first_of(" \n"));
    uint32_t bus = 0, addr = 0;
    return usbeject::parseAddress(a, bus, addr) ? std::string(a) : std::string{};
}
// `… sernum="4C5300" …` → 4C5300
inline std::string serialOf(std::string_view pnpinfo) {
    const size_t p = pnpinfo.find("sernum=\"");
    if (p == std::string_view::npos) return {};
    const std::string_view s = pnpinfo.substr(p + 8);
    const size_t end = s.find('"');
    return end == std::string_view::npos ? std::string{} : std::string(s.substr(0, end));
}

struct Device { std::string address, serial; };                 // a USB storage device there is
// Which of them the disk is, to switch it off; "" when that isn't sure.
inline std::string deviceOf(const std::vector<Device>& there, const std::string& ident, size_t usb_disks) {
    std::string found;
    if (!ident.empty())
        for (const auto& d : there) if (d.serial == ident) { if (!found.empty()) return {}; found = d.address; }
    return !found.empty() ? found : there.size() == 1 && usb_disks == 1 ? there[0].address : std::string{};
}

}  // namespace fbx::xserver::sticks
