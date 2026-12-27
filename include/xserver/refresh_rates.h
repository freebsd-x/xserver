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

}  // namespace fbx::xserver::refresh
