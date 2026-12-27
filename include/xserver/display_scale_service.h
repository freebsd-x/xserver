#pragma once
#include <cstdint>
#include <functional>

namespace fbx::xserver {

// The primary screen's scale, kept for the next start (Settings > Display, through
// com.freebsdx.Display's SetOutputScale).
class DisplayScaleService {
public:
    // `apply` is given the saved scale at once, then each new one.
    static void init(std::function<void(uint32_t)> apply) noexcept;
    // One of those offered (100, 150, 200, 300): applied and saved. Another: false, and nothing's done.
    static bool set(uint32_t pct) noexcept;
};

}  // namespace fbx::xserver
