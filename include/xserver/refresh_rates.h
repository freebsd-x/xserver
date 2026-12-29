#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

// The refresh rates a screen offers at one size, from its list of modes.
namespace fbx::xserver::refresh {

struct Mode { uint32_t width = 0, height = 0, hz = 0; bool interlaced = false; };

// Slowest first. 59.94 and 60 Hz (119.88 and 120…) are one choice to a person: the faster.
[[nodiscard]] inline std::vector<uint32_t> offered(const std::vector<Mode>& modes, uint32_t width, uint32_t height) {
    std::vector<uint32_t> all;
    for (const auto& m : modes)
        if (m.width == width && m.height == height && m.hz && !m.interlaced) all.push_back(m.hz);
    std::ranges::sort(all);
    std::vector<uint32_t> rates;
    for (uint32_t hz : all) {
        if (!rates.empty() && hz - rates.back() <= 1) rates.back() = hz;
        else rates.push_back(hz);
    }
    return rates;
}

// The mode for a rate: exactly it, or else one 1 Hz away; -1 without one.
[[nodiscard]] inline int find(const std::vector<Mode>& modes, uint32_t width, uint32_t height, uint32_t hz) {
    for (uint32_t off = 0; off <= 1; ++off)
        for (size_t i = 0; i < modes.size(); ++i) {
            const auto& m = modes[i];
            if (m.width != width || m.height != height || m.interlaced || !m.hz) continue;
            if (m.hz + off == hz || m.hz == hz + off) return static_cast<int>(i);
        }
    return -1;
}

// Every size and rate it offers (as `offered` has them at each size): the largest first,
// and at one size the fastest first.
[[nodiscard]] inline std::vector<Mode> sizes(const std::vector<Mode>& modes) {
    std::vector<Mode> all;
    for (const auto& m : modes) {
        if (m.interlaced || !m.hz || std::ranges::any_of(all, [&](const Mode& a) { return a.width == m.width && a.height == m.height; })) continue;
        for (uint32_t hz : offered(modes, m.width, m.height)) all.push_back({m.width, m.height, hz});
    }
    std::ranges::stable_sort(all, [](const Mode& a, const Mode& b) {
        const uint64_t pa = uint64_t{a.width} * a.height, pb = uint64_t{b.width} * b.height;
        return pa != pb ? pa > pb : a.width != b.width ? a.width > b.width : a.hz > b.hz;
    });
    return all;
}

}  // namespace fbx::xserver::refresh
