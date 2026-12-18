#pragma once

// Where a window dragged to the edge of the screen goes. Header-only, unit-tested.

#include <cmath>
#include <cstdint>

#include "shared/snap_layouts.h"

namespace fbx::xserver::snap {

enum class To : uint8_t { Nowhere, Left, Right, TopLeft, TopRight, BottomLeft, BottomRight, Whole };

constexpr float kEdge   = 2.0f;     // how near the edge the pointer must be,
constexpr float kCorner = 64.0f;    // and how near the corner, along it

// The pointer at x, y of a screen this size.
[[nodiscard]] inline To at(float x, float y, float width, float height) noexcept {
    const bool left = x <= kEdge, right = x >= width - 1 - kEdge, top = y <= kEdge;
    const bool high = y <= kCorner, low = y >= height - kCorner;
    if (left  || (top && x <= kCorner))         return high ? To::TopLeft  : low ? To::BottomLeft  : To::Left;
    if (right || (top && x >= width - kCorner)) return high ? To::TopRight : low ? To::BottomRight : To::Right;
    return top ? To::Whole : To::Nowhere;
}

struct Frame { float x, y, w, h; };

// The frame, title bar included, in a screen `width` wide of which `height` is free.
[[nodiscard]] inline Frame frame(To to, float width, float height) noexcept {
    const float w = width * 0.5f, h = std::floor(height * 0.5f);
    switch (to) {
        case To::Left:        return {0, 0, w, height};
        case To::Right:       return {w, 0, w, height};
        case To::TopLeft:     return {0, 0, w, h};
        case To::TopRight:    return {w, 0, w, h};
        case To::BottomLeft:  return {0, h, w, h};
        case To::BottomRight: return {w, h, w, h};
        case To::Nowhere:
        case To::Whole:       break;
    }
    return {0, 0, width, height};
}

// The layout and zone (shared/snap_layouts.h) of a place dragged to: halves or quarters.
[[nodiscard]] inline bool zoneOf(To to, uint8_t& layout, uint8_t& zone) noexcept {
    namespace s = fbx::shared::snaps;
    switch (to) {
        case To::Left:        layout = s::kHalves;   zone = 0; return true;
        case To::Right:       layout = s::kHalves;   zone = 1; return true;
        case To::TopLeft:     layout = s::kQuarters; zone = 0; return true;
        case To::TopRight:    layout = s::kQuarters; zone = 1; return true;
        case To::BottomLeft:  layout = s::kQuarters; zone = 2; return true;
        case To::BottomRight: layout = s::kQuarters; zone = 3; return true;
        case To::Nowhere:
        case To::Whole:       break;
    }
    return false;
}

}  // namespace fbx::xserver::snap
