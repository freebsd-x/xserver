#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace fbx::xserver {

// Input that waited (the desktop was busy) is read one device after another: all the keys, then
// all the mouse did, or the other way round. Handled so, what was typed after a click came
// before it. `order` says in which order it happened.
struct Happened {
    const void* device = nullptr;
    uint64_t    at = 0;      // 0: no time of its own (a device added): nothing passes it
};

inline std::vector<size_t> order(const std::vector<Happened>& all) {
    std::vector<size_t> out(all.size());
    std::vector<uint64_t> at(all.size());
    std::map<const void*, uint64_t> last;   // (one device's own order stays, whatever its times say)
    size_t from = 0;
    const auto sort = [&](size_t to) {
        std::stable_sort(out.begin() + static_cast<ptrdiff_t>(from), out.begin() + static_cast<ptrdiff_t>(to), [&](size_t a, size_t b) { return at[a] < at[b]; });
    };
    for (size_t i = 0; i < all.size(); ++i) {
        out[i] = i;
        if (all[i].at == 0) {
            sort(i);
            from = i + 1;
            last.clear();
            continue;
        }
        auto& t = last[all[i].device];
        at[i] = t = std::max(t, all[i].at);
    }
    sort(all.size());
    return out;
}

}  // namespace fbx::xserver
