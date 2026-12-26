#pragma once

// A new password for an encrypted (GELI) disk that's in use. A disk nobody can open again is the
// end of everything on it, so there's a password that opens it, and is known to, at every moment:
// GELI keeps the disk's key in two slots, each under a password of its own. The new one goes in
// the free slot, is tried, and only then is the current one's slot emptied. Where both are taken
// (somebody's spare password: it stays) it's changed in place, tried, and put back if it's wrong.
// GELI itself never asks for the current password while the disk is open: it's checked here.

#include <cerrno>
#include <cstdint>
#include <string>
#include <string_view>

namespace fbx::xserver::diskops {

// The slots in use, from `geli dump`: "     keys: 0x01"; 0 when it doesn't say.
inline unsigned slotsUsed(std::string_view dumped) {
    const auto at = dumped.find(" keys: 0x");
    if (at == std::string_view::npos) return 0;
    unsigned n = 0;
    for (const char c : dumped.substr(at + 9, 2)) {
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0) break;
        n = n * 16 + static_cast<unsigned>(d);
    }
    return n & 3;
}

// Disk: used(), opens(slot, password), set(slot, password), empty(slot).
// 0; -EACCES: `current` isn't right; -EIO: not changed, `current` still opens it; -EILSEQ: neither does.
template <class Disk>
int32_t changePassword(Disk& disk, std::string_view current, std::string_view next) {
    int now = -1;
    const unsigned used = disk.used();
    for (int s = 0; s < 2 && now < 0; ++s)
        if ((used == 0 || (used >> s & 1)) && disk.opens(s, current)) now = s;
    if (now < 0) return -EACCES;
    if (used == 1u << now) {
        const int other = 1 - now;
        if (disk.set(other, next) && disk.opens(other, next) && disk.empty(now)) return 0;
        if (disk.opens(now, current)) (void)disk.empty(other);
        else if (disk.opens(other, next)) return 0;             // (emptied, though it said otherwise)
        else return -EILSEQ;
        return -EIO;
    }
    if (disk.set(now, next) && disk.opens(now, next)) return 0;
    return disk.opens(now, current) || (disk.set(now, current) && disk.opens(now, current)) ? -EIO : -EILSEQ;
}

}  // namespace fbx::xserver::diskops
