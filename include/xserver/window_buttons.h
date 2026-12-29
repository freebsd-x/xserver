#pragma once

#include <algorithm>
#include <cstdint>

#include "xserver/window_stack.h"

namespace fbx::xserver {

// The buttons at the right end of a window's title bar, in Windows 11's way: minimize,
// maximize (or restore) and close, side by side and as tall as the bar, close outermost.
// Drawing and input both place them by what's here.

enum class TitleButton : uint8_t { None, Minimize, Maximize, Close };

constexpr float kButtonWidth = kButtonsWidth / 3.0f;   // 46

constexpr float kCornerRadius = 10.0f;     // rounded window top corners (a maximized one's are square)

// How wide a window's frame is: its content, without the shadow its client may draw.
inline float frameWidth(const Window& w) noexcept {
    return w.geom_w_ > 0 ? static_cast<float>(w.geom_w_) : w.size_.width_;
}

// How wide each button is, in a frame win_w wide (a very narrow one has narrow buttons).
constexpr float buttonWidth(float win_w) noexcept { return std::min(kButtonWidth, win_w * 0.25f); }

// A button's left edge, from the frame's.
constexpr float buttonX(TitleButton b, float win_w) noexcept {
    const float from_right = b == TitleButton::Close ? 1.0f : b == TitleButton::Maximize ? 2.0f : 3.0f;
    return win_w - from_right * buttonWidth(win_w);
}

// How much larger than it was drawn a window's picture is, each way: while it glides to
// another size, its app hasn't drawn it that large yet.
struct Stretch { float x = 1.0f, y = 1.0f; };
inline Stretch stretchOf(const Window& w, float scale) noexcept {
    const auto one = [scale](float shown, uint32_t drawn) {
        if (shown <= 0.0f || drawn == 0) return 1.0f;
        const float by = shown * scale / static_cast<float>(drawn);
        return by > 0.99f && by < 1.01f ? 1.0f : std::clamp(by, 0.1f, 10.0f);   // (a rounded pixel isn't one)
    };
    return {one(w.size_.width_, w.frame_w_), one(w.size_.height_, w.frame_h_)};
}

// The button at (x, y), counted from the top left corner of a bar this tall.
constexpr TitleButton buttonAt(float win_w, float bar_h, float x, float y) noexcept {
    if (y < 0.0f || y >= bar_h || x > win_w) return TitleButton::None;
    for (TitleButton b : {TitleButton::Close, TitleButton::Maximize, TitleButton::Minimize})
        if (x >= buttonX(b, win_w)) return b;
    return TitleButton::None;
}

} // namespace fbx::xserver
