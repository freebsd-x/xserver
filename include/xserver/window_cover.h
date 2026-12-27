#pragma once

// Whether windows cover all there is to see of another: what can't be seen needn't be drawn.
// When unsure it can be seen.

#include "xserver/window_stack.h"
#include "xserver/window_buttons.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace fbx::xserver::cover {

struct Area {
    float x0, y0, x1, y1;
    [[nodiscard]] bool empty() const noexcept { return x1 <= x0 || y1 <= y0; }
};

// All of `a` under `over` together, from the one at `i` on.
[[nodiscard]] inline bool under(const Area& a, const std::vector<Area>& over, size_t i = 0) {
    if (a.empty()) return true;
    for (; i < over.size(); ++i) {
        const Area& o = over[i];
        if (o.x0 >= a.x1 || o.x1 <= a.x0 || o.y0 >= a.y1 || o.y1 <= a.y0) continue;
        // What's left of it, on four sides, under the others.
        const float y0 = std::max(a.y0, o.y0), y1 = std::min(a.y1, o.y1);
        return under({a.x0, a.y0, a.x1, y0}, over, i + 1) && under({a.x0, y1, a.x1, a.y1}, over, i + 1) &&
               under({a.x0, y0, o.x0, y1}, over, i + 1) && under({o.x1, y0, a.x1, y1}, over, i + 1);
    }
    return false;
}

// A window with its title bar, but for its round corners: a window right over one of the
// same size covers it. (Within the arc, a tenth of a pixel to spare.)
inline void addSolid(const Window& w, std::vector<Area>& to) {
    const float x0 = w.position_.x_, y0 = w.position_.y_ - w.barAbove(), x1 = x0 + w.size_.width_, y1 = w.position_.y_ + w.size_.height_;
    if (w.is_maximized_ || w.is_fullscreen_) { to.push_back({x0, y0, x1, y1}); return; }
    const bool all = w.own_bar_ > 0.0f;                 // (a bar of ours: round at the top only)
    for (const auto& [in, down] : {std::pair{0.0f, kCornerRadius}, std::pair{3.0f, 3.0f}, std::pair{kCornerRadius, 0.0f}})
        to.push_back({x0 + in, y0 + down, x1 - in, all ? y1 - down : y1});
}

// It hides what's behind it: a program of ours (they draw on a solid ground), all there,
// its last frame as large as it is.
[[nodiscard]] inline bool hides(const Window& w) noexcept {
    const auto still = [](float a, float b) { return std::abs(a - b) < 0.5f; };
    return w.resizes_ && !w.is_shell_ && !w.is_subsurface_ && w.layer_ < 0 && !w.is_minimized_ && !w.tab_hidden_ && w.surface_image_ != VK_NULL_HANDLE &&
           w.opacity_ >= 1.0f && w.target_opacity_ >= 1.0f && w.scale_ == 1.0f && w.target_scale_ == 1.0f && !w.is_resizing_ && !w.is_dragging_ &&
           w.geom_w_ == 0 && w.clip_w_ == 0.0f &&
           still(w.size_.width_, w.target_size_.width_) && still(w.size_.height_, w.target_size_.height_) &&
           still(w.position_.x_, w.target_position_.x_) && still(w.position_.y_, w.target_position_.y_) &&
           static_cast<float>(w.frame_w_) + 1.0f >= w.size_.width_ * w.frame_scale_ && static_cast<float>(w.frame_h_) + 1.0f >= w.size_.height_ * w.frame_scale_;
}

// The window at `at` of a workspace's, the last on top, is all behind others. (One that
// moves or grows, or shows more than itself, isn't taken for that.)
[[nodiscard]] inline bool covered(const std::vector<Window>& windows, size_t at) {
    const Window& w = windows[at];
    if (w.is_minimized_ || w.scale_ != 1.0f || w.target_scale_ != 1.0f || w.is_dragging_ || w.geom_w_ > 0) return false;
    std::vector<Area> over;
    for (size_t i = at + 1; i < windows.size(); ++i)
        if (windows[i].output_idx_ == w.output_idx_ && hides(windows[i])) addSolid(windows[i], over);
    if (over.empty()) return false;
    constexpr size_t kMost = 24;                         // (the ones on top will do)
    if (over.size() > kMost) over.erase(over.begin(), over.end() - kMost);
    std::vector<Area> own;
    addSolid(w, own);
    return std::ranges::all_of(own, [&](const Area& a) { return under(a, over); });
}

}  // namespace fbx::xserver::cover

namespace fbx::xserver {

inline std::vector<std::pair<uint32_t, bool>> WindowStack::seenWindows() const {
    std::vector<std::pair<uint32_t, bool>> out;
    for (const auto& ws : workspaces_)
        for (size_t i = 0; i < ws.windows_.size(); ++i) {
            const Window& w = ws.windows_[i];
            if (!isAppWindow(w) || w.tab_hidden_ || w.is_fullscreen_ || w.surface_image_ == VK_NULL_HANDLE) continue;
            const bool small = std::ranges::any_of(pictures_, [&](const Picture& p) { return p.surface_id_ == w.surface_id_; });
            out.emplace_back(w.surface_id_, small || (w.is_minimized_ ? w.opacity_ > 0.02f : !cover::covered(ws.windows_, i)));
        }
    return out;
}

}  // namespace fbx::xserver
