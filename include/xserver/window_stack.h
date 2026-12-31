#pragma once

#include "xkit/layout.h"
#include "xserver/window_layout.h"
#include "xserver/window_place.h"
#include "xserver/window_snap.h"
#include "shared/protocol.h"
#include <array>
#include <chrono>
#include <functional>
#include <cmath>
#include <vector>
#include <optional>
#include <algorithm>
#include <tuple>
#include <utility>
#include <unordered_map>
#include <string>
#include <vulkan/vulkan.h>
#include <iostream>

namespace fbx::xserver {

enum class LayoutMode {
    Floating,
    Tiling,
    MissionControl
};

// Describes one output in global (desktop-wide) logical coordinate space.
// Physical pixels = logical * scale_. Outputs are laid out horizontally.
struct OutputInfo {
    float x_offset_{0.0f};  // logical pixels from left edge
    float width_{1920.0f};  // logical pixels
    float height_{1080.0f}; // logical pixels
    float scale_{1.0f};     // HiDPI scale factor (1.0 = no scaling, 2.0 = Retina)
    // Physical dimensions (set separately, not part of layout):
    float phys_width_{1920.0f};
    float phys_height_{1080.0f};
    // VRR (Variable Refresh Rate / FreeSync / G-Sync / AdaptiveSync):
    bool  vrr_capable_{false}; // hardware supports DRM VRR_ENABLED property
    bool  vrr_enabled_{false}; // VRR is currently active on this output
    // HDR (High Dynamic Range):
    bool     hdr_capable_{false};       // hardware supports HDR_OUTPUT_METADATA connector property
    bool     hdr_enabled_{false};       // HDR is currently active on this output
    uint32_t hdr_max_luminance_{0};     // peak luminance in nits (0 = not configured)
    uint64_t monitor_{0};               // which monitor it is (DrmDevice::monitorKey); 0: not known
};

// How tall the title bar we draw above a window's content is.
constexpr float kTitleBarHeight = 28.0f;
// How wide the window's buttons are together, at its right end.
constexpr float kButtonsWidth = 138.0f;
// How much of an output's bottom the shell's dock covers (it's drawn over windows).
// What the taskbar is (xshell main.cc and shell_second_bar.cc draw theirs this tall, and Files'
// desktop icons keep clear of it): 72 had a maximized window end 16 px above the bar drawn,
// the wallpaper showing between, and clicks there went to the bar and did nothing.
constexpr float kDockHeight = 56.0f;

struct Window {
    uint32_t surface_id_;
    VkImage surface_image_{VK_NULL_HANDLE};
    xkit::Offset position_{0, 0};       // global coordinates
    xkit::Size size_{0, 0};
    xkit::Offset target_position_{0, 0};
    xkit::Size target_size_{0, 0};

    xkit::Offset velocity_{0, 0};
    xkit::Size size_velocity_{0, 0};

    float scale_{1.0f};
    float target_scale_{1.0f};
    float scale_velocity_{0.0f};

    float opacity_{1.0f};
    float target_opacity_{1.0f};
    float opacity_velocity_{0.0f};

    // What scale_ shrinks it toward, as drawn (input goes by where it is): its middle, its
    // top left (the overview's grid), or a point on the screen (its taskbar button).
    enum class About : uint8_t { Middle, TopLeft, Point };
    About scale_about_{About::Middle};
    xkit::Offset scale_point_{0, 0};

    int8_t layer_{-1};           // -1 = not a layer surface; 0-3 = zwlr_layer_shell layer
    bool is_modal_{false};       // xdg_dialog_v1: blocks input to all other windows
    bool is_shell_{false};
    // Only this part of it is drawn (clip_w_ 0: all of it), in screen coordinates: the
    // desktop's popups lifted over the windows (#39).
    float clip_x_{0.0f}, clip_y_{0.0f}, clip_w_{0.0f}, clip_h_{0.0f};
    bool is_subsurface_{false};  // wl_subsurface: no decorations, position tracks parent
    uint32_t parent_id_{0};      // parent surface_id (valid when is_subsurface_)
    float    sub_x_{0.0f};       // offset from parent's top-left corner
    float    sub_y_{0.0f};
    bool is_dragging_{false};
    bool is_minimized_{false};
    // Behind another tab of its group (the Browser's tabs, one process each): not drawn,
    // in no list (the taskbar's, Alt+Tab's), and not brought back by a raise. The group
    // shows as the one in front.
    bool tab_hidden_{false};
    // The workspace it's on (0 the first). On another than the one in view it's put aside:
    // minimized, to all that asks, and back as it was when that workspace is gone to.
    uint8_t desk_{0};
    bool aside_{false};
    bool is_maximized_{false};
    bool is_snapped_{false};     // in a half or a quarter of the screen
    // Snapped with others (#38): its group (0: none), and the layout and zone it's in
    // (shared/snap_layouts.h).
    uint32_t snap_group_{0};
    uint8_t  snap_layout_{0}, snap_zone_{0};
    // Covers its output, without a frame; what it goes back to.
    bool is_fullscreen_{false};
    struct {
        xkit::Offset position_{0, 0};
        xkit::Size size_{0, 0};
    } windowed_;
    uint32_t toplevel_parent_id_{0};     // xdg_toplevel parent surface id (0 = none)
    bool     is_resizing_{false};
    uint32_t resize_edges_{0};           // XDG resize edge bitmask (L=4,R=8,B=2)
    xkit::Offset resize_cursor_start_{0, 0};
    xkit::Offset resize_pos_start_{0, 0};
    xkit::Size   resize_size_start_{0, 0};
    xkit::Offset drag_offset_{0, 0};
    xkit::Offset drag_from_{0, 0};       // the pointer, as it began
    struct {
        xkit::Offset position_{0, 0};
        xkit::Size size_{0, 0};
    } drag_rect_;                        // and the window: what restoring it goes back to

    xkit::Offset damage_pos_{0, 0};
    xkit::Size damage_size_{0, 0};
    // The parts of that which did, if they're known (none: all of it may have); and those
    // told of a frame still to come.
    struct Area { float x, y, w, h; };
    std::vector<Area> damage_areas_, areas_next_;
    bool damage_full_{true};     // all of it changed (as for a window just added: one
                                 // just gone may have had its id and its place)

    struct {
        xkit::Offset position_{0, 0};
        xkit::Size size_{0, 0};
    } restore_rect_;

    uint32_t output_idx_{0};  // which physical output this window lives on
    // Where it was on a monitor that was pulled out, from that monitor's left; and where it
    // was put instead: still there, it goes back when that monitor is plugged in again.
    struct Rect { xkit::Offset at{0, 0}; xkit::Size size{0, 0}; };
    struct {
        uint64_t monitor{0};      // 0: none
        Rect was, restore, windowed, put;
        bool maximized{false}, snapped{false}, fullscreen{false};
    } away_;
    std::string title_{""};   // window title bar text (UTF-8)
    uint32_t badge_{0};       // how many things wait in it, as its app said: on the taskbar
    std::string app_{};       // the installed app it belongs to, for its place (""  = none)
    uint32_t born_{0};        // new when it's added, only (assistant_look.h)
    uint32_t gen_{0};         // new when it's added and when its title changes (assistant_look.h)

    // xdg_surface.set_window_geometry: content rect within the buffer.
    // geom_w_ == 0 means not set; buffer covers the full surface area.
    // When set, the buffer is rendered at (position_ - geom_{x,y}) so that
    // the geometry top-left aligns with position_. Shadows outside the
    // geometry rect are visible but do not receive SSD chrome.
    int32_t geom_x_{0}, geom_y_{0}, geom_w_{0}, geom_h_{0};

    // The size of the client's last frame, in its pixels, and how many of those to a
    // logical one it was drawn at (HiDPI; protocol.h's kScales).
    uint32_t frame_w_{0}, frame_h_{0};
    float    frame_scale_{1.0f};
    // Its client draws at the display's scale when told it (kScales).
    bool     scales_{false};
    // Its client draws at the size it's told (protocol.h's kResizes): target_size_ is
    // ours to decide, and a frame doesn't change it. What it was last told, and when.
    bool     resizes_{false};
    uint32_t told_w_{0}, told_h_{0};
    std::chrono::steady_clock::time_point told_at_{};
    // Its client takes the size it draws, but can be asked for one (protocol.h's
    // kAsksSizes: the Wayland bridge's): of its content, still to be told; and how it was
    // last told it is (kIsMaximized…).
    bool     asks_{false};
    std::optional<xkit::Size> ask_;
    uint32_t told_is_{0};
    std::array<int32_t, 6> told_at_place_{};   // (takePlacesToTell)
    // Its client draws its whole frame (title bar, edges, shadow): we draw none.
    bool     own_frame_{false};

    // How tall the title bar is that its client draws itself, at the top of its content.
    // 0: we draw one, above the content.
    float    own_bar_{0.0f};
    struct BarSpan { float from, to; };
    std::vector<BarSpan> bar_spans_;        // where that bar takes clicks (protocol.h's BarSpans)
    std::vector<BarSpan> bar_spans_next_;   // a list still coming
    struct BarTab { uint32_t id; BarSpan tab, cross; };
    std::vector<BarTab> bar_tabs_, bar_tabs_next_;   // the tabs in it (protocol.h's BarTab), as those
    bool     bar_light_{false};             // it's light: dark signs on the buttons

    // What of its frame is above its content, and how tall its title bar is either way.
    [[nodiscard]] float barAbove() const noexcept {
        return is_shell_ || is_subsurface_ || layer_ >= 0 || own_bar_ > 0.0f || own_frame_ ? 0.0f : kTitleBarHeight;
    }
    // The size of what's in its frame: without the shadow its client may draw around it.
    [[nodiscard]] xkit::Size content() const noexcept {
        return geom_w_ > 0 && geom_h_ > 0 ? xkit::Size{static_cast<float>(geom_w_), static_cast<float>(geom_h_)} : size_;
    }
    // Its content is to be this big: at once, or once its client has drawn it so.
    void sizeTo(xkit::Size s) noexcept {
        if (asks_) ask_ = s;
        else target_size_ = s;
    }
    // …and is, or is on its way to be.
    [[nodiscard]] xkit::Size sizeWanted() const noexcept { return !asks_ ? target_size_ : ask_ ? *ask_ : geom_w_ > 0 ? content() : target_size_; }
    [[nodiscard]] uint32_t is() const noexcept {
        return (is_maximized_ ? shared::kIsMaximized : 0) | (is_fullscreen_ ? shared::kIsFullscreen : 0) |
               (is_resizing_ ? shared::kIsResizing : 0);
    }
    [[nodiscard]] float barHeight() const noexcept { return own_bar_ > 0.0f ? own_bar_ : barAbove(); }
    // Sends it to where its frame, title bar included, is this rectangle.
    void placeFrame(float x, float y, float width, float height) noexcept {
        target_position_ = {x, y + barAbove()};
        sizeTo({width, std::max(1.0f, height - barAbove())});
    }
};

class Workspace {
public:
    Workspace() = default;

    std::vector<Window> windows_;
    LayoutMode layout_mode_{LayoutMode::Floating};
    float  master_ratio_{0.6f};   // master-column fraction in Tiling mode [0.1,0.9]
    size_t master_count_{1};      // windows in the master column

    // Tiles windows per-output using the provided output geometry.
    void applyTiling(const std::vector<OutputInfo>& outputs) noexcept {
        if (windows_.empty() || outputs.empty()) return;

        if (layout_mode_ == LayoutMode::Tiling) {
            // Master/stack tiling per output: the first window is the master
            // (master_ratio_ of the width), the rest stack in the side column.
            // Geometry is the pure layout::masterStack() helper (unit-tested).
            for (size_t oi = 0; oi < outputs.size(); ++oi) {
                const auto& out = outputs[oi];
                std::vector<Window*> bucket;
                for (auto& w : windows_) {
                    if (!w.is_shell_ && !w.is_subsurface_ && !w.is_minimized_ && w.layer_ < 0 && w.output_idx_ == oi)
                        bucket.push_back(&w);
                }
                if (bucket.empty()) continue;
                auto rects = layout::masterStack(
                    bucket.size(), out.x_offset_, 0.0f,
                    out.width_, out.height_, master_ratio_, master_count_);
                for (size_t i = 0; i < bucket.size(); ++i) {
                    bucket[i]->placeFrame(rects[i].x, rects[i].y, rects[i].w, rects[i].h);
                    bucket[i]->target_scale_    = 1.0f;
                }
            }
        } else if (layout_mode_ == LayoutMode::MissionControl) {
            // Mission-control overview across each output independently.
            for (size_t oi = 0; oi < outputs.size(); ++oi) {
                const auto& out = outputs[oi];
                std::vector<Window*> bucket;
                for (auto& w : windows_) {
                    if (!w.is_shell_ && !w.is_subsurface_ && !w.is_minimized_ && w.layer_ < 0 && w.output_idx_ == oi)
                        bucket.push_back(&w);
                }
                if (bucket.empty()) continue;
                size_t cols = static_cast<size_t>(std::ceil(std::sqrt(static_cast<float>(bucket.size()))));
                float cell_w = out.width_  / static_cast<float>(cols);
                float cell_h = out.height_ / static_cast<float>(cols);
                float padding = 40.0f;
                for (size_t idx = 0; idx < bucket.size(); ++idx) {
                    float x = out.x_offset_ + (idx % cols) * cell_w + padding;
                    float y = (idx / cols) * cell_h + padding;
                    bucket[idx]->target_position_ = {x, y};
                    bucket[idx]->target_scale_    = 0.8f / static_cast<float>(cols);
                    bucket[idx]->scale_about_     = Window::About::TopLeft;
                }
            }
        } else {
            // Floating: restore scale (not a minimized one's: it's in the taskbar)
            for (auto& w : windows_) {
                if (!w.is_shell_ && !w.is_minimized_) w.target_scale_ = 1.0f;
            }
        }
    }
};

class WindowStack {
public:
    // The workspaces a person has (Super+1..9): a window's desk_ says which it's on, and all
    // the windows are in the one list. (The lists of kWorkspaceCount are an older way, unused.)
    static constexpr uint8_t kDesks = 9;
    static constexpr int kWorkspaceCount = 1;
    // workspace_count defaults to kWorkspaceCount (production); tests pass a larger
    // count to exercise the multi-workspace paths while the default stays single.
    explicit WindowStack(int workspace_count = kWorkspaceCount) {
        if (workspace_count < 1) workspace_count = 1;
        for (int i = 0; i < workspace_count; ++i) workspaces_.emplace_back();
        // Default single-output layout at 1× scale
        outputs_.push_back({0.0f, 1920.0f, 1080.0f, 1.0f, 1920.0f, 1080.0f});
    }

    // Called on startup and on DRM hot-plug to update the output layout.
    // Preserves per-output scale factors set by the user.
    void setOutputLayout(std::vector<OutputInfo> outputs) noexcept {
        if (outputs.empty()) return;
        // Preserve any scale values already configured for each output
        // (another monitor on that socket: what that one had, or none)
        for (const auto& o : outputs_)
            if (o.monitor_) monitor_scales_[o.monitor_] = o.scale_;
        for (size_t i = 0; i < outputs.size(); ++i) {
            const auto known = monitor_scales_.find(outputs[i].monitor_);
            if (outputs[i].monitor_ && known != monitor_scales_.end()) outputs[i].scale_ = known->second;
            else if (i < outputs_.size() && outputs_[i].scale_ != 1.0f && (!outputs[i].monitor_ || !outputs_[i].monitor_))
                outputs[i].scale_ = outputs_[i].scale_;
        }
        const std::vector<OutputInfo> before = std::exchange(outputs_, std::move(outputs));
        // Recompute logical dims using scale
        for (auto& o : outputs_) {
            o.width_  = o.phys_width_  / o.scale_;
            o.height_ = o.phys_height_ / o.scale_;
        }
        placeOutputs();
        followOutputs(before);
        sendAway();
        updateLayout();
        placeSecondBar();
    }

    // The taskbar on the second screen (shared::kSecondBarSurfaceId): along output 1's
    // bottom, as the shell's is along output 0's. None with one screen (or the same on both).
    static constexpr uint32_t kSecondBarId = 996;
    struct BarPlace { float x, y, w, h; };
    [[nodiscard]] std::optional<BarPlace> secondBar() const noexcept {
        if (outputs_.size() < 2) return std::nullopt;
        const OutputInfo& o = outputs_[1];
        return BarPlace{o.x_offset_, o.height_ - kDockHeight, o.width_, kDockHeight};
    }
    [[nodiscard]] bool onSecondBar(xkit::Offset p) const noexcept {
        const auto b = secondBar();
        return b && p.x_ >= b->x && p.x_ < b->x + b->w && p.y_ >= b->y && p.y_ < b->y + b->h;
    }
    // Puts it there, or out of sight while there's no second screen.
    void placeSecondBar() noexcept {
        const auto at = secondBar();
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != kSecondBarId || !w.is_shell_) continue;
                if (at) {
                    w.position_ = w.target_position_ = {at->x, at->y};
                    w.size_ = w.target_size_ = {at->w, at->h};
                    w.opacity_ = w.target_opacity_ = 1.0f;
                } else {
                    w.position_ = w.target_position_ = {-100000.0f, -100000.0f};
                    w.opacity_ = w.target_opacity_ = 0.0f;
                }
                w.restore_rect_ = {w.position_, w.size_};
            }
    }

    // How large an output is, or the first where there's none of that number.
    [[nodiscard]] xkit::Size screenOf(uint32_t idx) const noexcept {
        return idx < outputs_.size() ? xkit::Size{outputs_[idx].width_, outputs_[idx].height_} : xkit::Size{screen_w_, screen_h_};
    }
    // The output this x is on.
    [[nodiscard]] uint32_t outputForX(float x) const noexcept {
        for (uint32_t i = 0; i < outputs_.size(); ++i) {
            if (x >= outputs_[i].x_offset_ &&
                x <  outputs_[i].x_offset_ + outputs_[i].width_)
                return i;
        }
        // Beyond an edge: the outermost there, whichever number it has.
        uint32_t best = 0;
        for (uint32_t i = 1; i < outputs_.size(); ++i) {
            const bool lefter = outputs_[i].x_offset_ < outputs_[best].x_offset_;
            if (x < 0.0f || x < outputs_[best].x_offset_ ? lefter : !lefter) best = i;
        }
        return best;
    }

    // Where a point is once the outputs, which were `before`, have been arranged anew: as
    // far from its own screen's left edge as it was.
    [[nodiscard]] float followX(float x, const std::vector<OutputInfo>& before) const noexcept {
        for (const auto& was : before) {
            if (x < was.x_offset_ || x >= was.x_offset_ + was.width_ || !was.monitor_) continue;
            const auto now = std::ranges::find(outputs_, was.monitor_, &OutputInfo::monitor_);
            return now == outputs_.end() ? x - was.x_offset_ : x - was.x_offset_ + now->x_offset_;
        }
        return x;
    }
    // Which side of the first screen the second is on, from the next setOutputLayout.
    void setSecondLeft(bool left) noexcept { second_left_ = left; }
    // The output next to this one on that side (-1 left, 1 right), or this one.
    [[nodiscard]] uint32_t outputBeside(uint32_t idx, int side) const noexcept {
        if (idx >= outputs_.size()) return idx;
        uint32_t best = idx;
        for (uint32_t i = 0; i < outputs_.size(); ++i) {
            const float by = (outputs_[i].x_offset_ - outputs_[idx].x_offset_) * static_cast<float>(side);
            if (by > 0.0f && (best == idx || by < (outputs_[best].x_offset_ - outputs_[idx].x_offset_) * static_cast<float>(side))) best = i;
        }
        return best;
    }

    // Set HiDPI scale for a specific output. Immediately recomputes logical dims.
    void setOutputScale(size_t idx, float scale) noexcept {
        if (idx >= outputs_.size() || scale <= 0.0f) return;
        const std::vector<OutputInfo> before = outputs_;
        outputs_[idx].scale_  = scale;
        outputs_[idx].width_  = outputs_[idx].phys_width_  / scale;
        outputs_[idx].height_ = outputs_[idx].phys_height_ / scale;
        placeOutputs();
        followOutputs(before);
        updateLayout();
    }

    // The pointer at (x, y), kept on the screens; on the first only (the lock and sign-in
    // screens are there).
    [[nodiscard]] std::pair<float, float> keepPointer(float x, float y, bool first_only = false) const noexcept {
        std::vector<layout::ScreenSpan> spans;
        for (const auto& o : outputs_) {
            spans.push_back({o.x_offset_, o.width_, o.height_});
            if (first_only) break;
        }
        return layout::keepOnScreens(spans, x, y);
    }
    [[nodiscard]] float outputLeft(size_t idx) const noexcept { return idx < outputs_.size() ? outputs_[idx].x_offset_ : 0.0f; }
    [[nodiscard]] float getOutputScale(size_t idx) const noexcept {
        return (idx < outputs_.size()) ? outputs_[idx].scale_ : 1.0f;
    }

    void setVrrCapable(size_t idx, bool capable) noexcept {
        if (idx < outputs_.size()) outputs_[idx].vrr_capable_ = capable;
    }

    void setVrrEnabled(size_t idx, bool enabled) noexcept {
        if (idx < outputs_.size()) outputs_[idx].vrr_enabled_ = enabled;
    }

    [[nodiscard]] bool isVrrCapable(size_t idx) const noexcept {
        return (idx < outputs_.size()) && outputs_[idx].vrr_capable_;
    }

    [[nodiscard]] bool isVrrEnabled(size_t idx) const noexcept {
        return (idx < outputs_.size()) && outputs_[idx].vrr_enabled_;
    }

    void setHdrCapable(size_t idx, bool capable) noexcept {
        if (idx < outputs_.size()) outputs_[idx].hdr_capable_ = capable;
    }
    void setHdrEnabled(size_t idx, bool enabled) noexcept {
        if (idx < outputs_.size()) outputs_[idx].hdr_enabled_ = enabled;
    }
    [[nodiscard]] bool isHdrCapable(size_t idx) const noexcept {
        return (idx < outputs_.size()) && outputs_[idx].hdr_capable_;
    }
    [[nodiscard]] bool isHdrEnabled(size_t idx) const noexcept {
        return (idx < outputs_.size()) && outputs_[idx].hdr_enabled_;
    }

    void setScreenSize(float w, float h) noexcept {
        // w and h here are physical pixels (from DRM); store both physical and logical.
        screen_w_ = w; screen_h_ = h;
        if (!outputs_.empty()) {
            outputs_[0].phys_width_  = w;
            outputs_[0].phys_height_ = h;
            outputs_[0].width_  = w / outputs_[0].scale_;
            outputs_[0].height_ = h / outputs_[0].scale_;
            screen_w_ = outputs_[0].width_;
            screen_h_ = outputs_[0].height_;
        }
    }

    // Returns windows that belong to output_idx (or are shell windows),
    // with positions adjusted to output-local coordinates.
    // How small a window starts as it opens, and ends as it closes.
    static constexpr float kOpeningScale = 0.94f;
    static constexpr float kMinimizedScale = 0.15f;

    // Drawn `s` times its size, toward `about` (its frame and the margins of its buffer too).
    static void scaleAbout(Window& a, xkit::Offset about, float s) noexcept {
        a.position_ = {about.x_ + (a.position_.x_ - about.x_) * s, about.y_ + (a.position_.y_ - about.y_) * s};
        a.size_ = {a.size_.width_ * s, a.size_.height_ * s};
        const auto by = [s](int32_t v) { return static_cast<int32_t>(std::lround(static_cast<float>(v) * s)); };
        a.geom_x_ = by(a.geom_x_);
        a.geom_y_ = by(a.geom_y_);
        a.geom_w_ = a.geom_w_ > 0 ? std::max(1, by(a.geom_w_)) : 0;   // (0: not set)
        a.geom_h_ = a.geom_w_ > 0 ? std::max(1, by(a.geom_h_)) : a.geom_h_;
    }

    // Reduce Motion (accessibility): nothing grows, shrinks or fades.
    void setReduceMotion(bool on) noexcept { reduce_motion_ = on; }
    [[nodiscard]] bool reduceMotion() const noexcept { return reduce_motion_; }

    // Where each window's taskbar button is (the shell says): minimizing goes there.
    void setTaskbarSpot(uint32_t surface_id, xkit::Offset at) noexcept { taskbar_spots_[surface_id] = at; }
    void clearTaskbarSpots() noexcept { taskbar_spots_.clear(); }

    // Closed windows still fading out: drawn, but not there for anything else.
    [[nodiscard]] std::vector<Window>& fading() noexcept { return fading_; }
    [[nodiscard]] const std::vector<Window>& fading() const noexcept { return fading_; }

    [[nodiscard]] std::vector<Window> getWindowsForOutput(size_t output_idx) const noexcept {
        const auto& ws = workspaces_[active_workspace_];
        float x_off = (output_idx < outputs_.size()) ? outputs_[output_idx].x_offset_ : 0.0f;

        // A window that isn't moving is on whole pixels of the screen. (Centred on a half
        // one, all of it was blurred.)
        const float scale = getOutputScale(output_idx);
        const auto whole = [scale, x_off](const Window& w) -> xkit::Offset {
            xkit::Offset at{w.position_.x_ - x_off, w.position_.y_};
            if (scale <= 0.0f || std::abs(w.position_.x_ - w.target_position_.x_) > 0.1f ||
                std::abs(w.position_.y_ - w.target_position_.y_) > 0.1f) return at;
            return {std::round(at.x_ * scale) / scale, std::round(at.y_ * scale) / scale};
        };

        // Likewise its size, if its frame is as many pixels as that to within one: 691 at
        // 150% is 1036.5, and drawn in 1037, which went blurred into the half.
        const auto exact = [scale](Window& w) {
            const auto side = [scale](float now, float wanted, uint32_t pixels) {
                return std::abs(now - wanted) < 0.1f && std::abs(static_cast<float>(pixels) - now * scale) <= 1.0f
                           ? static_cast<float>(pixels) / scale : now;
            };
            if (scale <= 0.0f || w.frame_w_ == 0 || w.frame_h_ == 0) return;
            w.size_ = {side(w.size_.width_, w.target_size_.width_, w.frame_w_), side(w.size_.height_, w.target_size_.height_, w.frame_h_)};
        };

        // A window's scale, as it's drawn: about its middle (opening, closing), its top
        // left, or a point (minimizing into its taskbar button). Its menus go with it.
        struct Shrink { xkit::Offset about; float scale; };
        std::unordered_map<uint32_t, Shrink> shrunk;
        const auto shrink = [&shrunk, x_off](Window& a, const Window& w) {
            if (std::abs(w.scale_ - 1.0f) < 0.0005f || w.is_shell_) return;
            const float cw = w.geom_w_ > 0 ? static_cast<float>(w.geom_w_) : a.size_.width_;
            const float ch = w.geom_w_ > 0 ? static_cast<float>(w.geom_h_) : a.size_.height_;
            const xkit::Offset about = w.scale_about_ == Window::About::Point ? xkit::Offset{w.scale_point_.x_ - x_off, w.scale_point_.y_}
                                     : w.scale_about_ == Window::About::TopLeft ? a.position_
                                     : xkit::Offset{a.position_.x_ + cw * 0.5f, a.position_.y_ + ch * 0.5f};
            shrunk[w.surface_id_] = {about, w.scale_};
            scaleAbout(a, about, w.scale_);
        };

        std::vector<Window> result;
        result.reserve(ws.windows_.size() + fading_.size());
        for (const Window* one : stacked()) {
            const Window& w = *one;
            if (w.is_subsurface_) {
                const auto part = partOf(w);
                if (!part) continue; // its window isn't here
                const xkit::Offset at = whole(*part->window);
                Window adjusted = w;
                adjusted.position_ = {at.x_ + part->by.x_, at.y_ + part->by.y_};
                adjusted.opacity_ *= part->window->opacity_;     // (gone with it to another workspace)
                exact(adjusted);
                result.push_back(std::move(adjusted));
                continue;
            }
            // Layer surfaces and shell surfaces appear on all outputs.
            if (!w.is_shell_ && w.layer_ < 0 && w.output_idx_ != output_idx) continue;
            Window adjusted = w;
            // Shift to output-local coordinates so the compositor renders correctly.
            adjusted.position_            = whole(w);
            adjusted.target_position_.x_ -= x_off;
            exact(adjusted);
            shrink(adjusted, w);
            result.push_back(std::move(adjusted));
        }
        for (auto& sub : result) {
            if (!sub.is_subsurface_) continue;
            const auto part = partOf(sub);
            if (!part) continue;
            if (auto it = shrunk.find(part->window->surface_id_); it != shrunk.end())
                scaleAbout(sub, it->second.about, it->second.scale);
        }
        // Closed, still fading (their pictures are kept till then: VulkanCompositor::hold):
        // above the windows, under all that's above those.
        std::vector<Window> closed;
        for (const auto& w : fading_) {
            if (w.output_idx_ != output_idx) continue;
            Window adjusted = w;
            adjusted.position_.x_ -= x_off;
            adjusted.target_position_.x_ -= x_off;
            shrink(adjusted, w);
            closed.push_back(std::move(adjusted));
        }
        const auto over = std::find_if(result.begin(), result.end(), [this](const Window& w) { return level(w) > kWindowLevel; });
        result.insert(over, std::make_move_iterator(closed.begin()), std::make_move_iterator(closed.end()));
        if (output_idx == 0 && !lifts_.empty()) addLifts(result);
        if (output_idx == 0 && !pictures_.empty()) addPictures(result);
        return result;
    }

    // Legacy accessor used by single-output paths (returns all windows, global coords).
    [[nodiscard]] const std::vector<Window>& getWindows() const noexcept {
        return workspaces_[active_workspace_].windows_;
    }

    [[nodiscard]] std::vector<Window>& getWindowsMutable() noexcept {
        return workspaces_[active_workspace_].windows_;
    }

    // Global top-left of a window's surface by id, for converting the global
    // cursor position into surface-local coordinates. Returns {0,0} for the
    // shell / an unknown id (both are anchored at the origin).
    [[nodiscard]] xkit::Offset windowOrigin(uint32_t surface_id) const noexcept {
        const auto& ws = workspaces_[active_workspace_];
        for (const auto& w : ws.windows_) {
            if (w.surface_id_ != surface_id) continue;
            const auto part = partOf(w);
            if (!part) break;
            return {part->window->position_.x_ + part->by.x_, part->window->position_.y_ + part->by.y_};
        }
        return {0.0f, 0.0f};
    }

    // ── What hangs on a window ──

    // The window a part of one is in (a menu's, a submenu's: its parent may be a menu), and
    // how far from that window's corner it is. A window is its own. None: it's gone.
    struct PartOf { const Window* window; xkit::Offset by; };
    [[nodiscard]] std::optional<PartOf> partOf(const Window& part) const noexcept {
        const auto& wins = workspaces_[active_workspace_].windows_;
        const Window* w = &part;
        xkit::Offset by{0.0f, 0.0f};
        for (int deep = 0; w->is_subsurface_; ++deep) {
            by = {by.x_ + w->sub_x_, by.y_ + w->sub_y_};
            const auto up = std::ranges::find(wins, w->parent_id_, &Window::surface_id_);
            if (up == wins.end() || deep == kDeepest) return std::nullopt;
            w = &*up;
        }
        return PartOf{w, by};
    }

    // Everything here, the lowest first: how it's drawn, and so what a click is on. A
    // window's menus are right above it, then its dialogs, each with its own; together they
    // are as high as the one of these windows used last. (Drawn above every window but
    // clicked as if below, a dialog under another window took none of its clicks.)
    [[nodiscard]] std::vector<const Window*> stacked() const {
        const auto& wins = workspaces_[active_workspace_].windows_;
        std::unordered_map<uint32_t, size_t> where;
        for (size_t i = 0; i < wins.size(); ++i) where.emplace(wins[i].surface_id_, i);
        const auto parent = [&](size_t i) -> std::optional<size_t> {
            const uint32_t up = wins[i].is_subsurface_ ? wins[i].parent_id_ : wins[i].toplevel_parent_id_;
            const auto it = up ? where.find(up) : where.end();
            return it == where.end() || it->second == i ? std::nullopt : std::optional{it->second};
        };
        std::vector<std::vector<size_t>> menus(wins.size()), dialogs(wins.size());
        std::vector<size_t> last(wins.size()), firsts;
        for (size_t i = 0; i < wins.size(); ++i) last[i] = i;
        for (size_t i = 0; i < wins.size(); ++i) {
            size_t top = i;
            for (int deep = 0; deep < kDeepest; ++deep) { if (const auto up = parent(top)) top = *up; else break; }
            if (!wins[i].is_subsurface_) last[top] = std::max(last[top], i);
            if (const auto up = parent(i)) (wins[i].is_subsurface_ ? menus : dialogs)[*up].push_back(i);
            else firsts.push_back(i);
        }
        std::ranges::stable_sort(firsts, {}, [&](size_t i) { return last[i]; });

        std::vector<const Window*> out;
        std::vector<bool> in(wins.size(), false);
        out.reserve(wins.size());
        std::vector<size_t> todo;
        const auto add = [&](size_t first) {
            todo.push_back(first);
            while (!todo.empty()) {
                const size_t i = todo.back();
                todo.pop_back();
                if (in[i]) continue;
                in[i] = true;
                out.push_back(&wins[i]);
                for (const auto* of : {&dialogs[i], &menus[i]})     // (the last put there is the next taken)
                    todo.insert(todo.end(), of->rbegin(), of->rend());
            }
        };
        for (const size_t i : firsts) add(i);
        for (size_t i = 0; i < wins.size(); ++i) if (!in[i]) add(i);  // (each other's parents)
        std::ranges::stable_sort(out, {}, [this](const Window* w) { return level(*w); });
        return out;
    }

    [[nodiscard]] bool isResizing() const noexcept {
        const auto& ws = workspaces_[active_workspace_];
        return std::any_of(ws.windows_.begin(), ws.windows_.end(), [](const Window& w) { return w.is_resizing_; });
    }
    // True while a window is being moved via a title-bar drag. Used to suppress
    // hover cursor changes (e.g. resize-edge feedback) during an active move.
    [[nodiscard]] bool isDragging() const noexcept {
        const auto& ws = workspaces_[active_workspace_];
        return std::any_of(ws.windows_.begin(), ws.windows_.end(),
                           [](const Window& w) { return w.is_dragging_; });
    }

    // The window covers its output, or goes back to what it was. False if it can't.
    bool setFullscreen(uint32_t surface_id, bool on) noexcept {
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ != surface_id) continue;
            if (!isAppWindow(w) || !(w.resizes_ || w.asks_) || w.is_minimized_) return false;
            if (w.is_fullscreen_ == on) return true;
            if (!on) { leaveFullscreen(w); return true; }
            w.windowed_ = {w.target_position_, w.sizeWanted()};
            w.is_fullscreen_ = true;
            w.is_dragging_ = w.is_resizing_ = false;
            cover(w);
            return true;
        }
        return false;
    }
    [[nodiscard]] bool isFullscreen(uint32_t surface_id) const noexcept {
        for (const auto& w : workspaces_[active_workspace_].windows_)
            if (w.surface_id_ == surface_id) return w.is_fullscreen_;
        return false;
    }
    // Which full-screen window is drawn over the taskbar too (0: none): the one in use,
    // while the shell has nothing to show. True if that's another than it was.
    bool setCover(uint32_t surface_id) noexcept {
        const uint32_t now = isFullscreen(surface_id) ? surface_id : 0;
        return std::exchange(cover_, now) != now;
    }
    [[nodiscard]] uint32_t cover() const noexcept { return cover_; }

    void addWindow(uint32_t surface_id, VkImage image, float w, float h) noexcept {
        auto& ws = workspaces_[active_workspace_];
        // Place new window on the output that contains the current cursor, centered
        // on that output. Opening centered (rather than pinned to the top-left
        // corner) keeps the window's title-bar close button away from the launcher,
        // where the click that opened the app lands — which otherwise made a stray
        // follow-up click dismiss the window immediately. Clamp so the title bar
        // stays fully on-screen even for a near-fullscreen window.
        uint32_t oi = outputForX(cursor_x_);
        float x_off = (oi < outputs_.size()) ? outputs_[oi].x_offset_ : 0.0f;
        const xkit::Size room = screenOf(oi);
        float init_x = x_off + std::max(24.0f, (room.width_ - w) * 0.5f);
        float init_y = std::max(48.0f, (room.height_ - h) * 0.5f);
        ws.windows_.push_back({
            .surface_id_      = surface_id,
            .surface_image_   = image,
            .position_        = {init_x, init_y},
            .size_            = {w, h},
            .target_position_ = {init_x, init_y},
            .target_size_     = {w, h},
            .scale_           = reduce_motion_ ? 1.0f : kOpeningScale,
            .opacity_         = reduce_motion_ ? 1.0f : 0.0f,
            .target_opacity_  = 1.0f,
            .restore_rect_    = {{init_x, init_y}, {w, h}},
            .output_idx_      = oi
        });
        ws.windows_.back().desk_ = desk_;
        ws.windows_.back().gen_ = ++next_gen_;
        ws.windows_.back().born_ = next_gen_;
        // Apply any parent relationship set before this surface was added
        auto pit = pending_parents_.find(surface_id);
        if (pit != pending_parents_.end()) {
            uint32_t parent_id = pit->second;
            pending_parents_.erase(pit);
            setToplevelParent(surface_id, parent_id);
        }
        updateLayout();
    }

    // Add a wl_subsurface. The subsurface is rendered on top of its parent at
    // (parent.position + sub_x, parent.position + sub_y) — resolved each frame.
    // One that's there already is only moved (a menu given another place while it's open).
    void addSubsurface(uint32_t id, uint32_t parent_id, float sub_x, float sub_y) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == id && w.is_subsurface_) {
                    w.parent_id_ = parent_id;
                    w.sub_x_ = sub_x;
                    w.sub_y_ = sub_y;
                    return;
                }
        auto& ws = workspaces_[active_workspace_];
        ws.windows_.push_back({
            .surface_id_      = id,
            .surface_image_   = VK_NULL_HANDLE,
            .position_        = {sub_x, sub_y},
            .size_            = {0, 0},
            .target_position_ = {sub_x, sub_y},
            .target_size_     = {0, 0},
            .opacity_         = 1.0f,
            .target_opacity_  = 1.0f,
            .is_subsurface_   = true,
            .parent_id_       = parent_id,
            .sub_x_           = sub_x,
            .sub_y_           = sub_y,
        });
        // Subsurfaces are not tiled; don't trigger updateLayout()
    }

    // Update a subsurface's offset relative to its parent (from wl_subsurface.set_position).
    void updateSubsurfacePosition(uint32_t id, float sub_x, float sub_y) noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == id && w.is_subsurface_) {
                    w.sub_x_ = sub_x;
                    w.sub_y_ = sub_y;
                }
            }
        }
    }

    void addShellWindow(uint32_t surface_id, VkImage image, float w, float h) noexcept {
        std::cout << "[window_stack] Adding Shell Window ID: " << surface_id << " to " << workspaces_.size() << " workspace(s).\n";
        for (auto& ws : workspaces_) {
            ws.windows_.push_back({
                .surface_id_      = surface_id,
                .surface_image_   = image,
                .position_        = {0, 0},
                .size_            = {w, h},
                .target_position_ = {0, 0},
                .target_size_     = {w, h},
                .opacity_         = 1.0f,
                .target_opacity_  = 1.0f,
                .is_shell_        = true,
                .restore_rect_    = {{0, 0}, {w, h}}
            });
        }
        updateLayout();
        if (surface_id == kSecondBarId) placeSecondBar();
    }

    // Add a layer-shell surface (zwlr_layer_shell_v1). Appears in all workspaces.
    // layer: 0=background, 1=bottom, 2=top, 3=overlay
    void addLayerSurface(uint32_t id, uint32_t layer, float x, float y, float w, float h) noexcept {
        for (auto& ws : workspaces_) {
            ws.windows_.push_back({
                .surface_id_      = id,
                .surface_image_   = VK_NULL_HANDLE,
                .position_        = {x, y},
                .size_            = {w, h},
                .target_position_ = {x, y},
                .target_size_     = {w, h},
                .opacity_         = 1.0f,
                .target_opacity_  = 1.0f,
                .layer_           = static_cast<int8_t>(layer),
            });
        }
    }

    // Mark or unmark a toplevel surface as a modal dialog (xdg_dialog_v1).
    // While any modal surface exists, hit-testing ignores all non-modal windows.
    void setModal(uint32_t surface_id, bool modal) noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == surface_id)
                    w.is_modal_ = modal;
            }
        }
    }

    // Check if cursor is in a window's resize border. Returns {surface_id, edge_bitmask}.
    // Edges: left=4, right=8, bottom=2, bottom-left=6, bottom-right=10.
    [[nodiscard]] std::optional<std::pair<uint32_t, uint32_t>>
    resizeHitTest(xkit::Offset mouse_pos) const noexcept {
        constexpr float kRH = 6.0f;   // resize handle hit zone (kResizeHandle)
        for (const auto& [one, at, held] : pointable()) {
            const Window& w = *one;
            if (w.is_subsurface_) {              // (a menu over an edge covers it)
                if (within(w, at, mouse_pos)) return std::nullopt;
                continue;
            }

            float wx = w.position_.x_;
            float wy = w.position_.y_;
            float ww = w.content().width_;
            float wh = w.content().height_;

            bool in_x = (mouse_pos.x_ >= wx - kRH &&
                         mouse_pos.x_ <= wx + ww + kRH);
            bool in_y = (mouse_pos.y_ >= wy - w.barAbove() &&
                         mouse_pos.y_ <= wy + wh + kRH);
            if (!in_x || !in_y) continue;
            if (w.is_fullscreen_ || held) return std::nullopt;   // (it has no edges; its dialog is to be answered first)

            bool on_left   = (mouse_pos.x_ >= wx - kRH &&
                              mouse_pos.x_ <  wx + kRH * 0.5f);
            bool on_right  = (mouse_pos.x_ >  wx + ww - kRH * 0.5f &&
                              mouse_pos.x_ <= wx + ww + kRH);
            bool on_bottom = (mouse_pos.y_ >  wy + wh - kRH * 0.5f &&
                              mouse_pos.y_ <= wy + wh + kRH);

            // Inside this window: the edges of those behind it are covered.
            if (!on_left && !on_right && !on_bottom) return std::nullopt;

            uint32_t edges = 0;
            if (on_left)   edges |= 4;
            if (on_right)  edges |= 8;
            if (on_bottom) edges |= 2;
            return std::pair{w.surface_id_, edges};
        }
        return std::nullopt;
    }

    void startResize(uint32_t surface_id, xkit::Offset cursor, uint32_t edges) noexcept {
        auto& ws = workspaces_[active_workspace_];
        for (auto& w : ws.windows_) {
            if (w.surface_id_ == surface_id && !w.is_shell_ && w.layer_ < 0) {
                w.is_resizing_          = true;
                w.is_snapped_           = false;
                w.resize_edges_         = edges;
                w.resize_cursor_start_  = cursor;
                w.resize_pos_start_     = w.position_;
                w.resize_size_start_    = w.content();
                findPartners(ws, w);
                return;
            }
        }
    }

    // Those snapped with it whose edges are on a line it's moving (#38): the line between
    // them moves for all, as in Windows 11.
    void findPartners(const Workspace& ws, const Window& w) {
        partners_.clear();
        if (!resize_together_ || !w.snap_group_) return;
        constexpr float kNear = 2.0f;
        const float l = w.position_.x_, r = l + w.size_.width_, b = w.position_.y_ + w.size_.height_;
        const auto near = [](float a, float c) { return std::abs(a - c) <= kNear; };
        for (const auto& p : ws.windows_) {
            if (p.surface_id_ == w.surface_id_ || p.snap_group_ != w.snap_group_ || p.is_minimized_ || !p.resizes_) continue;
            const float pl = p.position_.x_, pr = pl + p.size_.width_;
            const float pt = p.position_.y_ - p.barAbove(), pb = p.position_.y_ + p.size_.height_;
            const Partner at{p.surface_id_, 0, 0, pl, pt, pr - pl, pb - pt};
            const auto add = [&](char by, uint8_t moves) { Partner q = at; q.by = by; q.moves = moves; partners_.push_back(q); };
            if (w.resize_edges_ & 8) { if (near(pl, r)) add('r', 4); else if (near(pr, r)) add('r', 8); }
            if (w.resize_edges_ & 4) { if (near(pr, l)) add('l', 8); else if (near(pl, l)) add('l', 4); }
            if (w.resize_edges_ & 2) { if (near(pt, b)) add('b', 1); else if (near(pb, b)) add('b', 2); }
        }
    }

    // How far a line may move (d) and leave every partner on it at least this big.
    void movePartners(float& d_r, float& d_l, float& d_b) noexcept {
        constexpr float kMinW = 320.0f, kMinH = 200.0f;
        for (const auto& p : partners_) {
            float& d = p.by == 'r' ? d_r : p.by == 'l' ? d_l : d_b;
            switch (p.moves) {
                case 4: d = std::min(d, p.w - kMinW); break;
                case 8: d = std::max(d, kMinW - p.w); break;
                case 1: d = std::min(d, p.h - kMinH); break;
                case 2: d = std::max(d, kMinH - p.h); break;
                default: break;
            }
        }
        auto& wins = workspaces_[active_workspace_].windows_;
        for (const auto& p : partners_) {
            const float d = p.by == 'r' ? d_r : p.by == 'l' ? d_l : d_b;
            for (auto& o : wins) {
                if (o.surface_id_ != p.id) continue;
                switch (p.moves) {
                    case 4: o.placeFrame(p.x + d, p.y, p.w - d, p.h); break;
                    case 8: o.placeFrame(p.x, p.y, p.w + d, p.h); break;
                    case 1: o.placeFrame(p.x, p.y + d, p.w, p.h - d); break;
                    case 2: o.placeFrame(p.x, p.y, p.w, p.h + d); break;
                    default: break;
                }
            }
        }
    }

    // Returns {surface_id, new_size} while a resize is in progress.
    [[nodiscard]] std::optional<std::pair<uint32_t, xkit::Size>>
    updateResize(xkit::Offset cursor) noexcept {
        auto& ws = workspaces_[active_workspace_];
        for (auto& w : ws.windows_) {
            if (!w.is_resizing_) continue;

            float dx = cursor.x_ - w.resize_cursor_start_.x_;
            float dy = cursor.y_ - w.resize_cursor_start_.y_;

            float new_x = w.resize_pos_start_.x_;
            float new_w = w.resize_size_start_.width_;
            float new_h = w.resize_size_start_.height_;
            // An app that lays itself out again needs room to; others are only scaled.
            const float min_w = w.resizes_ ? 320.0f : 120.0f, min_h = w.resizes_ ? 200.0f : 80.0f;

            if (w.resize_edges_ & 4) {          // left edge
                new_w = w.resize_size_start_.width_ - dx;
                new_w = std::max(new_w, min_w);
                new_x = w.resize_pos_start_.x_ + w.resize_size_start_.width_ - new_w;
            } else if (w.resize_edges_ & 8) {   // right edge
                new_w = std::max(w.resize_size_start_.width_ + dx, min_w);
            }
            float new_y = w.resize_pos_start_.y_;
            if (w.resize_edges_ & 2) {          // bottom edge
                new_h = std::max(w.resize_size_start_.height_ + dy, min_h);
            } else if (w.resize_edges_ & 1) {   // top edge (only of a frame its client draws)
                new_h = std::max(w.resize_size_start_.height_ - dy, min_h);
                new_y = w.resize_pos_start_.y_ + w.resize_size_start_.height_ - new_h;
            }
            if (!partners_.empty()) {           // those snapped with it go along (#38)
                float d_r = (new_x + new_w) - (w.resize_pos_start_.x_ + w.resize_size_start_.width_);
                float d_l = new_x - w.resize_pos_start_.x_;
                float d_b = new_h - w.resize_size_start_.height_;
                movePartners(d_r, d_l, d_b);
                if (w.resize_edges_ & 8) new_w = w.resize_size_start_.width_ + d_r;
                if (w.resize_edges_ & 4) { new_x = w.resize_pos_start_.x_ + d_l; new_w = w.resize_size_start_.width_ - d_l; }
                if (w.resize_edges_ & 2) new_h = w.resize_size_start_.height_ + d_b;
            }

            w.target_position_ = {new_x, new_y};
            w.sizeTo({new_w, new_h});

            return std::pair{w.surface_id_, xkit::Size{new_w, new_h}};
        }
        return std::nullopt;
    }

    void endResize() noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.is_resizing_)
                    w.position_ = w.target_position_; // commit left-edge position change
                w.is_resizing_ = false;
            }
        }
        partners_.clear();
    }

    // Set or clear the xdg_toplevel parent relationship.
    // Centers child on parent and ensures child renders above parent.
    void setToplevelParent(uint32_t child_id, uint32_t parent_id) noexcept {
        bool found = false;
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == child_id) {
                    w.toplevel_parent_id_ = parent_id;
                    found = true;
                }
            }
        }
        if (!found) {
            // Window not yet added — store for application in addWindow
            if (parent_id != 0) pending_parents_[child_id] = parent_id;
            else                 pending_parents_.erase(child_id);
            return;
        }
        if (parent_id == 0) return;
        followDesk(child_id, parent_id);

        auto& wins = workspaces_[active_workspace_].windows_;
        const auto child = std::ranges::find(wins, child_id, &Window::surface_id_);
        if (child != wins.end()) centreOnParent(*child, wins);
    }

    // A dialog in the middle of its window, with its title bar on the screen.
    void centreOnParent(Window& c, const std::vector<Window>& wins) const noexcept {
        const auto p = std::ranges::find(wins, c.toplevel_parent_id_, &Window::surface_id_);
        if (p == wins.end() || &*p == &c) return;
        float x = p->target_position_.x_ + (p->target_size_.width_  - c.target_size_.width_)  * 0.5f;
        float y = p->target_position_.y_ + (p->target_size_.height_ - c.target_size_.height_) * 0.5f;
        if (p->output_idx_ < outputs_.size()) {
            const auto& o = outputs_[p->output_idx_];
            x = std::max(o.x_offset_, std::min(x, o.x_offset_ + o.width_ - c.target_size_.width_));
            y = std::max(c.barAbove(), std::min(y, usableHeight(o.height_) - c.target_size_.height_));
        }
        c.position_ = c.target_position_ = {std::round(x), std::round(y)};
    }

    // Put a window just added where its app's last one was (`saved`, if anything's
    // kept), in view, and not exactly over another. `resizes`: it takes any size it's
    // told. The size it now has.
    xkit::Size placeWindow(uint32_t surface_id, const std::string& app,
                           const std::optional<place::Place>& saved, bool resizes) noexcept {
        auto& ws = workspaces_[active_workspace_];
        Window* win = nullptr;
        std::vector<place::Place> taken;
        for (auto& w : ws.windows_) {
            if (w.surface_id_ == surface_id) win = &w;
            else if (isAppWindow(w) && !w.is_minimized_ && !w.is_maximized_)
                taken.push_back(placeOf(w, w.target_position_, w.target_size_));
        }
        if (!win) return {0.0f, 0.0f};
        win->app_ = app;
        if (ws.layout_mode_ != LayoutMode::Floating || outputs_.empty()) return win->target_size_;   // (laid out there)

        place::Place p{win->target_position_.x_, win->target_position_.y_, win->target_size_.width_, win->target_size_.height_};
        std::vector<place::Screen> screens;
        for (const auto& o : outputs_) screens.push_back({o.x_offset_, o.width_, o.height_});
        size_t on = std::min<size_t>(win->output_idx_, screens.size() - 1);
        if (saved) {
            const size_t was_on = place::screenOf(*saved, screens, screens.size());
            place::Place q = *saved;
            if (!resizes) { q.w = p.w; q.h = p.h; q.maximized = false; }
            if (was_on < screens.size()) on = was_on;
            p = place::fit(q, screens[on]);
        }
        if (!p.maximized) p = place::beside(p, taken, screens[on]);
        win->output_idx_ = static_cast<uint32_t>(on);
        win->restore_rect_ = {{p.x, p.y}, {p.w, p.h}};
        win->is_maximized_ = p.maximized;
        if (p.maximized) {
            win->position_ = {outputs_[on].x_offset_, kTitleBarHeight};
            win->size_     = {outputs_[on].width_, usableHeight(outputs_[on].height_) - kTitleBarHeight};
        } else {
            win->position_ = {p.x, p.y};
            win->size_     = {p.w, p.h};
        }
        win->target_position_ = win->position_;
        win->target_size_     = win->size_;
        return win->size_;
    }

    // Told each app window's place as it goes; tellPlaces() tells those still open.
    void setOnPlace(std::function<void(const std::string& app, const place::Place&)> cb) noexcept { on_place_ = std::move(cb); }
    void tellPlaces() const noexcept {
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_) tellPlace(ws, w);
    }

    // Nothing more is told of the windows open now (what apps remember was reset).
    void forgetApps() noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) w.app_.clear();
    }

    // What hangs on a window: its subsurfaces (menus, popups) and the windows it's the
    // parent of (dialogs), and theirs, nearest first. They go when it goes.
    [[nodiscard]] std::vector<uint32_t> attachedTo(uint32_t surface_id) const {
        std::vector<uint32_t> out;
        std::vector<uint32_t> todo{surface_id};
        while (!todo.empty()) {
            const uint32_t p = todo.back();
            todo.pop_back();
            for (const auto& ws : workspaces_)
                for (const auto& w : ws.windows_)
                    if (w.surface_id_ != surface_id && std::ranges::find(out, w.surface_id_) == out.end() &&
                        ((w.is_subsurface_ && w.parent_id_ == p) || w.toplevel_parent_id_ == p)) {
                        out.push_back(w.surface_id_);
                        todo.push_back(w.surface_id_);
                    }
        }
        return out;
    }

    void removeWindow(uint32_t surface_id) noexcept {
        std::cout << "[window_stack] Removing Window ID: " << surface_id << "\n";
        if (surface_id == kDesktopId) { lifts_.clear(); dropped_.clear(); }           // (a new desktop starts with none)
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) {
                    tellPlace(ws, w);
                    // On screen: it fades, a little smaller, its picture kept till then.
                    if (&ws == &workspaces_[active_workspace_] && !reduce_motion_ && !w.is_shell_ && !w.is_subsurface_ &&
                        w.layer_ < 0 && !w.is_minimized_ && !w.is_fullscreen_ && w.opacity_ > 0.5f && w.surface_image_ != VK_NULL_HANDLE &&
                        std::ranges::none_of(fading_, [surface_id](const Window& f) { return f.surface_id_ == surface_id; })) {
                        Window f = w;
                        f.target_opacity_ = 0.0f;
                        f.target_scale_ = kOpeningScale;
                        f.scale_about_ = Window::About::Middle;
                        f.is_dragging_ = false;
                        fading_.push_back(std::move(f));
                    }
                }
        taskbar_spots_.erase(surface_id);
        for (auto& ws : workspaces_) {
            ws.windows_.erase(std::remove_if(ws.windows_.begin(), ws.windows_.end(),
                [surface_id](const Window& w) { return w.surface_id_ == surface_id; }),
                ws.windows_.end());
        }
        updateLayout();
    }

    // width × height: the frame's pixels, `frame_scale` of them to a logical one. Or
    // `logical`: the size they're shown at (kSized), which may be no whole multiple.
    void updateSurface(uint32_t surface_id, VkImage image, uint32_t width, uint32_t height,
                       float dx = 0, float dy = 0, float dw = 0, float dh = 0,
                       float frame_scale = 1.0f, xkit::Size logical = {0, 0}) noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == surface_id) {
                    // (Several frames since we last drew: all that any of them changed.)
                    const bool more = w.damage_size_.width_ > 0;
                    if (more && w.damage_areas_.empty()) w.damage_areas_.push_back({w.damage_pos_.x_, w.damage_pos_.y_, w.damage_size_.width_, w.damage_size_.height_});
                    if (w.areas_next_.empty()) w.damage_areas_.push_back({dx, dy, dw, dh});
                    else w.damage_areas_.insert(w.damage_areas_.end(), w.areas_next_.begin(), w.areas_next_.end());
                    w.areas_next_.clear();
                    if (w.damage_areas_.size() > 32) w.damage_areas_.clear();
                    // (A subsurface's dx, dy are where it goes.)
                    if (w.surface_image_ == VK_NULL_HANDLE || w.frame_w_ != width || w.frame_h_ != height ||
                        w.is_subsurface_ || dw <= 0 || dh <= 0) {
                        w.damage_full_ = true;
                    } else if (w.damage_size_.width_ <= 0) {
                        w.damage_pos_  = {dx, dy};
                        w.damage_size_ = {dw, dh};
                    } else {   // another frame since we last drew
                        const float x1 = std::max(w.damage_pos_.x_ + w.damage_size_.width_, dx + dw);
                        const float y1 = std::max(w.damage_pos_.y_ + w.damage_size_.height_, dy + dh);
                        w.damage_pos_  = {std::min(w.damage_pos_.x_, dx), std::min(w.damage_pos_.y_, dy)};
                        w.damage_size_ = {x1 - w.damage_pos_.x_, y1 - w.damage_pos_.y_};
                    }
                    const bool first = w.surface_image_ == VK_NULL_HANDLE;
                    w.surface_image_ = image;
                    w.frame_w_ = width;
                    w.frame_h_ = height;
                    w.frame_scale_ = frame_scale;
                    // (A frame drawn before the client knew its window's new size put
                    // the old one back.)
                    if (ws.layout_mode_ == LayoutMode::Floating && !w.resizes_ && !w.is_shell_) {
                        w.target_size_ = logical.width_ > 0 ? logical
                                                            : xkit::Size{(float)width / frame_scale, (float)height / frame_scale};
                        // (Centred for the size it was offered, a small dialog was far up and left.)
                        if (first && w.toplevel_parent_id_ != 0) { w.size_ = w.target_size_; centreOnParent(w, ws.windows_); }
                    }
                }
            }
        }
    }

    // One of the areas its next frame changes (protocol.h's ChangedArea).
    void addChanged(uint32_t surface_id, const Window::Area& a) {
        if (!(a.w > 0) || !(a.h > 0) || !std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(a.w) || !std::isfinite(a.h)) return;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id && w.areas_next_.size() < 8) w.areas_next_.push_back(a);
    }

    struct Told { uint32_t surface_id, width, height, is{0}; };   // (is: what stride_ says)

    // A frame's length in logical pixels.
    [[nodiscard]] static uint32_t frameLogical(uint32_t px, float scale) noexcept {
        return scale > 0.0f ? static_cast<uint32_t>(std::lround(static_cast<double>(px) / scale)) : px;
    }

    // This window's client draws at the display's scale (protocol.h's kScales).
    void setScales(uint32_t surface_id) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id && !w.is_subsurface_) w.scales_ = true;
    }
    [[nodiscard]] bool scales(uint32_t surface_id) const noexcept {
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) return w.scales_;
        return false;
    }

    // The display's scale changed: each window whose client draws at it, with the
    // logical size it's to draw at. Shell surfaces cover the screen, whose logical
    // size changed with the scale: they take it now.
    [[nodiscard]] std::vector<Told> rescaled() noexcept {
        std::vector<Told> out;
        const auto seen = [&](uint32_t id) {
            return std::any_of(out.begin(), out.end(), [&](const Told& t) { return t.surface_id == id; });
        };
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (!w.scales_ || w.is_subsurface_ || w.layer_ >= 0) continue;
                if (w.is_shell_ && w.surface_id_ == kSecondBarId) continue;   // (secondBarTold: its own size)
                const xkit::Size screen = screenOf(w.output_idx_);         // (the one it's on)
                const float left = w.output_idx_ < outputs_.size() ? outputs_[w.output_idx_].x_offset_ : 0.0f;
                if (w.is_shell_) {
                    w.size_ = w.target_size_ = {screen_w_, screen_h_};
                    w.restore_rect_ = {{0, 0}, {screen_w_, screen_h_}};
                }
                else if (w.is_fullscreen_) cover(w);
                else if (w.asks_ && w.is_maximized_) fill(w);
                else if (w.resizes_ && !w.is_minimized_) {
                    // It keeps its logical size, as far as the screen's new one has room
                    // for it (below the title bar), and stays on the screen.
                    const float bar = w.barAbove();
                    const float room_h = std::max(200.0f, screen.height_ - bar);
                    w.target_size_ = {std::min(w.target_size_.width_, screen.width_), std::min(w.target_size_.height_, room_h)};
                    w.target_position_ = {left + std::clamp(w.target_position_.x_ - left, 0.0f, std::max(0.0f, screen.width_ - w.target_size_.width_)),
                                          std::clamp(w.target_position_.y_, bar, std::max(bar, screen.height_ - w.target_size_.height_))};
                }
                // An outside program's (the Wayland bridge's) takes the size it draws, so it's
                // asked for one that fits: of its content, without the shadow it may draw.
                xkit::Size wanted = w.target_size_;
                if (w.ask_) wanted = *std::exchange(w.ask_, std::nullopt);
                else if (!w.is_shell_ && !w.resizes_ && !w.is_minimized_) {   // (a full-screen one resizes)
                    constexpr float kTitleBar = 28.0f;
                    if (w.geom_w_ > 0) wanted = {static_cast<float>(w.geom_w_), static_cast<float>(w.geom_h_)};
                    wanted = {std::min(wanted.width_, screen.width_), std::min(wanted.height_, std::max(200.0f, screen.height_ - kTitleBar))};
                    w.target_position_ = {left + std::clamp(w.target_position_.x_ - left, 0.0f, std::max(0.0f, screen.width_ - wanted.width_)),
                                          std::clamp(w.target_position_.y_, kTitleBar, std::max(kTitleBar, screen.height_ - wanted.height_))};
                }
                if (seen(w.surface_id_)) continue;
                const uint32_t width = toldSize(w.is_shell_ ? screen_w_ : wanted.width_);
                const uint32_t height = toldSize(w.is_shell_ ? screen_h_ : wanted.height_);
                if (w.resizes_ || w.asks_) { w.told_w_ = width; w.told_h_ = height; w.told_at_ = std::chrono::steady_clock::now(); }
                out.push_back({w.surface_id_, width, height, tellIs(w)});
            }
        return out;
    }

    // This window's client draws at the size it's told; its first is the one it has.
    void setResizes(uint32_t surface_id) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || w.is_subsurface_ || w.is_shell_) continue;
                w.resizes_ = true;
                w.told_w_ = toldSize(w.target_size_.width_);
                w.told_h_ = toldSize(w.target_size_.height_);
            }
    }

    // This window's client can be asked for a size (protocol.h's kAsksSizes).
    void setAsks(uint32_t surface_id) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id && !w.is_subsurface_ && !w.is_shell_) w.asks_ = true;
    }
    // Its client draws its frame itself, or leaves it to us. The frame's top stays.
    void setOwnFrame(uint32_t surface_id, bool own) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || !w.asks_ || w.own_frame_ == own) continue;
                const float before = w.barAbove();
                w.own_frame_ = own;
                const float by = w.barAbove() - before;
                w.restore_rect_.position_.y_ += by;
                w.windowed_.position_.y_ += by;
                if (w.is_fullscreen_) continue;
                w.position_.y_ += by;
                w.target_position_.y_ += by;
                if (w.is_maximized_ || w.is_snapped_) {   // it fills what it filled
                    const xkit::Size s = w.sizeWanted();
                    w.sizeTo({s.width_, s.height_ - by});
                }
            }
    }
    // Maximized or not: as its client asks. (Not one that covers the screen: it's put back
    // as it was before that.)
    void setMaximized(uint32_t surface_id, bool on) noexcept {
        for (const auto& w : workspaces_[active_workspace_].windows_)
            if (w.surface_id_ == surface_id && !w.is_fullscreen_ && !w.is_minimized_ && w.is_maximized_ != on) {
                maximizeWindow(surface_id);
                return;
            }
    }

    // This window's client draws its own title bar, this tall (protocol.h's kDrawsBar).
    // It keeps its frame: what was above its content is in it now.
    void setOwnBar(uint32_t surface_id, float height) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || w.is_subsurface_ || w.is_shell_ || w.own_bar_ > 0.0f) continue;
                const float above = w.barAbove();
                w.own_bar_ = height;
                w.position_.y_ -= above;
                w.target_position_.y_ -= above;
                w.size_.height_ += above;
                w.target_size_.height_ += above;
                if (w.is_maximized_) {   // opened so: what it goes back to as well
                    w.restore_rect_.position_.y_ -= above;
                    w.restore_rect_.size_.height_ += above;
                }
            }
    }

    // Some of the stretches of its bar that take clicks; with the last, they all count.
    void addBarSpans(uint32_t surface_id, const std::vector<Window::BarSpan>& spans, bool first, bool last,
                     bool light, size_t most) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || w.own_bar_ <= 0.0f) continue;
                if (first) w.bar_spans_next_.clear();
                for (const auto& s : spans)
                    if (std::isfinite(s.from) && std::isfinite(s.to) && s.from < s.to && w.bar_spans_next_.size() < most)
                        w.bar_spans_next_.push_back(s);
                if (!last) continue;
                w.bar_spans_ = std::move(w.bar_spans_next_);
                w.bar_spans_next_.clear();
                w.bar_light_ = light;
            }
    }

    // One of the tabs in its bar; with the last, they count. (id 0: there are none.)
    void addBarTab(uint32_t surface_id, const Window::BarTab& tab, bool first, bool last, size_t most) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || w.own_bar_ <= 0.0f) continue;
                if (first) w.bar_tabs_next_.clear();
                const bool sane = std::isfinite(tab.tab.from) && std::isfinite(tab.tab.to) &&
                                  std::isfinite(tab.cross.from) && std::isfinite(tab.cross.to) &&
                                  tab.tab.from < tab.tab.to && tab.cross.from <= tab.cross.to;
                if (tab.id != 0 && sane && w.bar_tabs_next_.size() < most) w.bar_tabs_next_.push_back(tab);
                if (!last) continue;
                w.bar_tabs_ = std::move(w.bar_tabs_next_);
                w.bar_tabs_next_.clear();
            }
    }

    // The tab at a point of the topmost window there, and whether that's its close sign.
    struct TabHit {
        uint32_t surface_id{0}, tab{0};
        bool     cross{false};
        float from{0};   // where the tab starts in its window (it moves as one is dragged past it)
        bool operator==(const TabHit& o) const noexcept { return surface_id == o.surface_id && tab == o.tab && cross == o.cross; }
    };
    [[nodiscard]] std::optional<TabHit> tabHitTest(xkit::Offset at) const noexcept {
        const auto id = bodyHitTest(at);
        if (!id) return std::nullopt;
        for (const auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ != *id || w.is_subsurface_ || w.is_fullscreen_) continue;
            const float x = at.x_ - w.position_.x_, y = at.y_ - (w.position_.y_ - w.barAbove());
            if (y < 0.0f || y >= w.barHeight() || x >= w.size_.width_ - kButtonsWidth) return std::nullopt;
            for (const auto& t : w.bar_tabs_)
                if (x >= t.tab.from && x < t.tab.to) return TabHit{*id, t.id, x >= t.cross.from && x < t.cross.to, t.tab.from};
        }
        return std::nullopt;
    }

    // (Told its size in the frame loop: takeSizesToTell.)
    [[nodiscard]] bool resizes(uint32_t surface_id) const noexcept {
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) return w.resizes_ || w.asks_;
        return false;
    }

    // The windows whose client is to be told a new size now (and it's taken as told). One
    // at a time each: the next once it has drawn at the last (a drag makes many, and each
    // is new buffers and a layout), or has taken too long to.
    [[nodiscard]] std::vector<Told> takeSizesToTell(std::chrono::steady_clock::time_point now) noexcept {
        constexpr auto kPatience = std::chrono::milliseconds(250);
        std::vector<Told> out;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.asks_) {
                    if (!w.ask_ && w.told_is_ == w.is()) continue;
                    const xkit::Size drawn = w.geom_w_ > 0 ? w.content() : w.target_size_, s = w.sizeWanted();
                    // (Being dragged larger: the next once it has drawn the last.)
                    if (w.is_resizing_ && (toldSize(drawn.width_) != w.told_w_ || toldSize(drawn.height_) != w.told_h_) &&
                        now - w.told_at_ < kPatience) continue;
                    w.ask_.reset();
                    w.told_w_ = toldSize(s.width_);
                    w.told_h_ = toldSize(s.height_);
                    w.told_at_ = now;
                    out.push_back({w.surface_id_, w.told_w_, w.told_h_, tellIs(w)});
                    continue;
                }
                if (!w.resizes_) continue;
                const uint32_t width = toldSize(w.target_size_.width_), height = toldSize(w.target_size_.height_);
                if (width == w.told_w_ && height == w.told_h_) continue;
                const bool drawn = frameLogical(w.frame_w_, w.frame_scale_) == w.told_w_ &&
                                   frameLogical(w.frame_h_, w.frame_scale_) == w.told_h_;
                if (!drawn && now - w.told_at_ < kPatience) continue;
                w.told_w_ = width;
                w.told_h_ = height;
                w.told_at_ = now;
                out.push_back({w.surface_id_, width, height});
            }
        return out;
    }

    // Where windows whose clients place their own menus are now (protocol.h's WindowAt), if
    // that isn't what they were last told: x, y, and what of the screen there's room in.
    struct Place { uint32_t surface_id; std::array<int32_t, 6> at; };
    [[nodiscard]] std::vector<Place> takePlacesToTell() noexcept {
        std::vector<Place> out;
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (!w.asks_ || w.is_dragging_ || w.is_resizing_ || w.is_minimized_) continue;
            shared::snaps::Rect a = areaOf(w.surface_id_);
            if (w.is_fullscreen_) a.h = w.output_idx_ < outputs_.size() ? outputs_[w.output_idx_].height_ : screen_h_;
            const auto px = [](float v) { return static_cast<int32_t>(std::lround(v)); };
            const std::array<int32_t, 6> at{px(w.target_position_.x_), px(w.target_position_.y_), px(a.x), px(a.y), px(a.w), px(a.h)};
            if (at == w.told_at_place_) continue;
            w.told_at_place_ = at;
            out.push_back({w.surface_id_, at});
        }
        return out;
    }

    void clearDamage() noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                w.damage_size_ = {0, 0};
                w.damage_areas_.clear();
                w.damage_full_ = false;
            }
        }
    }

    void setWorkspace(size_t index) noexcept {
        if (index < workspaces_.size()) {
            active_workspace_ = index;
            target_scene_offset_ = -static_cast<float>(index) * screen_w_;
        }
    }

    [[nodiscard]] size_t getActiveWorkspace() const noexcept { return active_workspace_; }

    void slideWorkspace(int direction) noexcept {
        int next = static_cast<int>(active_workspace_) + direction;
        if (next >= 0 && next < (int)workspaces_.size())
            setWorkspace(static_cast<size_t>(next));
    }

    void startDrag(uint32_t surface_id, xkit::Offset mouse_pos) noexcept {
        auto& ws = workspaces_[active_workspace_];
        for (auto& w : ws.windows_) {
            if (w.surface_id_ == surface_id) {
                w.is_dragging_  = true;
                w.drag_offset_  = {mouse_pos.x_ - w.position_.x_, mouse_pos.y_ - w.position_.y_};
                w.drag_from_    = mouse_pos;
                w.drag_rect_    = {w.target_position_, w.sizeWanted()};
                landing_ = snap::To::Nowhere;
                drag_far_ = false;
                return;
            }
        }
    }

    // Track cursor position for output-aware window placement.
    void setCursorPosition(float x, float y) noexcept { cursor_x_ = x; cursor_y_ = y; }

    void updateDrag(xkit::Offset mouse_pos) noexcept {
        cursor_x_ = mouse_pos.x_; cursor_y_ = mouse_pos.y_;
        auto& ws = workspaces_[active_workspace_];
        for (auto& w : ws.windows_) {
            if (!w.is_dragging_) continue;
            // (A click by a hand that isn't quite still pulls nothing out, and puts nothing in.)
            if (!drag_far_) drag_far_ = std::abs(mouse_pos.x_ - w.drag_from_.x_) >= 8.0f || std::abs(mouse_pos.y_ - w.drag_from_.y_) >= 8.0f;
            if (drag_far_) w.snap_group_ = 0;           // (moved away from those it was snapped with)
            if (w.is_maximized_ || w.is_snapped_) {
                // Pulled out of its place: its own size again, held at the same part of
                // its title bar.
                if (!drag_far_) return;
                if (w.restore_rect_.size_.width_ > 0.0f) {
                    w.drag_offset_.x_ *= w.restore_rect_.size_.width_ / std::max(1.0f, w.sizeWanted().width_);
                    w.sizeTo(w.restore_rect_.size_);
                }
                w.is_maximized_ = w.is_snapped_ = false;
                w.drag_rect_ = {w.restore_rect_.position_, w.restore_rect_.size_};
            }
            w.target_position_ = {
                mouse_pos.x_ - w.drag_offset_.x_,
                mouse_pos.y_ - w.drag_offset_.y_
            };
            // Detect output migration: when the window centre crosses an output boundary.
            float cx = w.target_position_.x_ + w.content().width_  * 0.5f;
            uint32_t new_oi = outputForX(cx);
            if (new_oi != w.output_idx_) {
                std::cout << "[wm] Window " << w.surface_id_
                          << " migrated to output " << new_oi << "\n";
                w.output_idx_ = new_oi;
            }
            // At an edge of the screen the pointer's on. (Only one that draws at the size
            // it's told: another would be stretched.)
            landing_ = snap::To::Nowhere;
            landing_on_ = outputForX(mouse_pos.x_);
            if (drag_snaps_ && drag_far_ && w.resizes_ && w.toplevel_parent_id_ == 0 && ws.layout_mode_ == LayoutMode::Floating && landing_on_ < outputs_.size()) {
                const auto& o = outputs_[landing_on_];
                landing_ = snap::at(mouse_pos.x_ - o.x_offset_, mouse_pos.y_, o.width_, o.height_);
            }
            return;
        }
    }

    void endDrag() noexcept {
        if (const auto land = landing()) {
            for (auto& w : workspaces_[active_workspace_].windows_) {
                if (w.surface_id_ != land->surface_id_) continue;
                w.restore_rect_ = {w.drag_rect_.position_, w.drag_rect_.size_};
                w.output_idx_   = land->output_idx_;
                w.placeFrame(land->frame_.x, land->frame_.y, land->frame_.w, land->frame_.h);
                w.is_maximized_ = landing_ == snap::To::Whole;
                w.is_snapped_   = !w.is_maximized_;
                joinNewGroup(w, landing_);
                last_snapped_ = w.is_snapped_ ? w.surface_id_ : 0;
            }
        }
        landing_ = snap::To::Nowhere;
        for (auto& ws : workspaces_) for (auto& w : ws.windows_) w.is_dragging_ = false;
    }

    void cycleLayoutMode() noexcept {
        auto& ws = workspaces_[active_workspace_];
        if (ws.layout_mode_ == LayoutMode::Floating)       ws.layout_mode_ = LayoutMode::Tiling;
        else if (ws.layout_mode_ == LayoutMode::Tiling)    ws.layout_mode_ = LayoutMode::MissionControl;
        else                                                ws.layout_mode_ = LayoutMode::Floating;
        updateLayout();
    }

    // Grow/shrink the master column in Tiling mode (Super+[ / Super+]). Clamped to
    // [0.1, 0.9]; re-tiles immediately.
    void adjustMasterRatio(float delta) noexcept {
        auto& ws = workspaces_[active_workspace_];
        ws.master_ratio_ = std::clamp(ws.master_ratio_ + delta, 0.1f, 0.9f);
        updateLayout();
    }
    [[nodiscard]] float masterRatio() const noexcept {
        return workspaces_[active_workspace_].master_ratio_;
    }

    // Returns the surface_id if the point is in a window's title bar (drag zone).
    [[nodiscard]] std::optional<uint32_t> hitTest(xkit::Offset mouse_pos) const noexcept {
        for (const auto& [one, at, held] : pointable()) {
            const Window& w = *one;
            if (w.is_subsurface_ || w.is_fullscreen_) {  // (no title bar, and over all below it)
                if (within(w, at, mouse_pos)) return std::nullopt;
                continue;
            }
            if (w.own_frame_) continue;                  // (its client moves it: WindowAsk::Move)
            if (mouse_pos.x_ >= w.position_.x_ &&
                mouse_pos.x_ <= w.position_.x_ + w.content().width_ &&
                mouse_pos.y_ >= w.position_.y_ - w.barAbove() &&
                mouse_pos.y_ <= w.position_.y_ - w.barAbove() + w.barHeight()) {
                if (held) return std::nullopt;
                // (A control of its own in the bar: its content, there.)
                const float x = mouse_pos.x_ - w.position_.x_;
                if (x < w.size_.width_ - kButtonsWidth)
                    for (const auto& s : w.bar_spans_)
                        if (x >= s.from && x < s.to) return std::nullopt;
                return w.surface_id_;
            }
        }
        return std::nullopt;
    }

    // Returns the surface_id if the point lands anywhere in the window (title bar + body),
    // or in one of its menus. A window with a dialog to be answered first: that dialog.
    [[nodiscard]] std::optional<uint32_t> bodyHitTest(xkit::Offset mouse_pos) const noexcept {
        for (const auto& [w, at, held] : pointable())
            if (within(*w, at, mouse_pos)) return held ? held : w->surface_id_;
        return std::nullopt;
    }

    // Move window to the top of the render stack (last drawn = on top).
    void raiseToFocus(uint32_t surface_id) noexcept {
        auto& wins = workspaces_[active_workspace_].windows_;
        auto it = std::find_if(wins.begin(), wins.end(),
            [surface_id](const Window& w) { return w.surface_id_ == surface_id; });
        if (it != wins.end() && it->is_subsurface_) {                    // (its window, then)
            const auto part = partOf(*it);
            if (!part) return;
            surface_id = part->window->surface_id_;
            it = std::ranges::find(wins, surface_id, &Window::surface_id_);
        }
        if (it != wins.end() && onDesks(*it)) goToDesk(it->desk_);       // (it's where it is)
        if (it != wins.end() && !it->is_shell_ && it->layer_ < 0) {
            Window win = std::move(*it);
            wins.erase(it);
            wins.push_back(std::move(win));
            // Minimized, it and its dialogs come back.
            for (auto& w : wins) {
                if (!w.is_minimized_ || w.tab_hidden_ || (w.surface_id_ != surface_id && w.toplevel_parent_id_ != surface_id)) continue;
                w.is_minimized_   = w.aside_ = false;
                w.target_opacity_ = 1.0f;
                w.target_scale_   = 1.0f;   // (out of the button it went into: scale_about_ stays)
                if (reduce_motion_) { w.scale_ = 1.0f; w.opacity_ = 1.0f; }
            }
        }
    }

    // Directional focus: return the visible window nearest to `current` in
    // direction `d` (window centres from their target rects), or `current` if
    // none. The caller updates its focus + calls raiseToFocus.
    [[nodiscard]] uint32_t focusDirection(uint32_t current, layout::Dir d) const noexcept {
        const auto& wins = workspaces_[active_workspace_].windows_;
        std::vector<layout::WinCenter> centers;
        for (const auto& w : wins) {
            if (w.is_shell_ || w.is_minimized_ || w.layer_ >= 0 || w.is_subsurface_) continue;
            centers.push_back({ w.surface_id_,
                                w.target_position_.x_ + w.target_size_.width_  * 0.5f,
                                w.target_position_.y_ + w.target_size_.height_ * 0.5f });
        }
        return layout::pickDirectional(centers, current, d);
    }

    // Promote a window to the tiling master slot (dwm-style "zoom"). Master is
    // the first tiled window in list order; swap the target into it. If the
    // target already is master, swap with the next tiled window so a repeat
    // press toggles. Re-tiles.
    void swapWithMaster(uint32_t surface_id) noexcept {
        auto& wins = workspaces_[active_workspace_].windows_;
        auto tiled = [](const Window& w) {
            return !w.is_shell_ && !w.is_minimized_ && w.layer_ < 0 && !w.is_subsurface_;
        };
        std::vector<size_t> idx;
        for (size_t i = 0; i < wins.size(); ++i) if (tiled(wins[i])) idx.push_back(i);
        if (idx.size() < 2) return;

        size_t master = idx[0];
        size_t target = master;
        for (size_t i : idx) if (wins[i].surface_id_ == surface_id) { target = i; break; }
        if (target == master) target = idx[1];   // focused is master → promote next
        std::swap(wins[master], wins[target]);
        updateLayout();
    }

    void minimizeWindow(uint32_t surface_id) noexcept {
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if ((w.surface_id_ == surface_id || w.toplevel_parent_id_ == surface_id)
                    && !w.is_shell_ && w.layer_ < 0) {
                w.is_minimized_   = true;
                w.aside_          = false;
                w.target_opacity_ = 0.0f;
                w.target_scale_   = kMinimizedScale;
                // Into its taskbar button (its dialogs into its); else the taskbar below it.
                const auto spot = taskbar_spots_.find(w.toplevel_parent_id_ ? w.toplevel_parent_id_ : w.surface_id_);
                w.scale_about_ = Window::About::Point;
                w.scale_point_ = spot != taskbar_spots_.end() ? spot->second
                                 : xkit::Offset{w.position_.x_ + w.size_.width_ * 0.5f, screen_h_ - 24.0f};
                if (reduce_motion_) { w.scale_ = w.target_scale_; w.opacity_ = 0.0f; }
            }
        }
        // Below all the others: not the one used last.
        auto& wins = workspaces_[active_workspace_].windows_;
        std::stable_partition(wins.begin(), wins.end(), [](const Window& w) { return w.is_minimized_; });
    }

    void maximizeWindow(uint32_t surface_id) noexcept {
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ == surface_id && !w.is_shell_ && w.layer_ < 0) {
                if (w.is_fullscreen_) { leaveFullscreen(w); return; }
                w.snap_group_ = 0;
                if (w.is_maximized_) {
                    w.target_position_ = w.restore_rect_.position_;
                    w.sizeTo(w.restore_rect_.size_);
                    w.is_maximized_    = false;
                    w.is_snapped_      = false;
                } else {
                    if (!w.is_snapped_) w.restore_rect_ = {w.position_, w.content()};
                    w.is_snapped_ = false;
                    fill(w);
                    w.is_maximized_    = true;
                }
            }
        }
    }

    // Snap a window to the left or right half of its output.
    // direction: -1 = left half, +1 = right half
    void snapWindow(uint32_t surface_id, int direction) noexcept {
        snapTo(surface_id, direction < 0 ? snap::To::Left : snap::To::Right);
    }

    // Snap a window to one quarter of its output.
    // col: -1 = left half,  +1 = right half
    // row: -1 = top half,   +1 = bottom half
    void snapWindowQuarter(uint32_t surface_id, int col, int row) noexcept {
        snapTo(surface_id, row < 0 ? (col < 0 ? snap::To::TopLeft : snap::To::TopRight)
                                   : (col < 0 ? snap::To::BottomLeft : snap::To::BottomRight));
    }

    void snapTo(uint32_t surface_id, snap::To to) noexcept {
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ != surface_id || w.is_shell_ || w.layer_ >= 0) continue;
            if (w.is_fullscreen_) { leaveFullscreen(w); return; }
            if (!w.is_maximized_ && !w.is_snapped_)
                w.restore_rect_ = {w.position_, w.content()};
            const snap::Frame f = snapFrame(to, w.output_idx_);
            w.placeFrame(f.x, f.y, f.w, f.h);
            w.is_maximized_ = to == snap::To::Whole;
            w.is_snapped_   = to != snap::To::Whole;
            joinNewGroup(w, to);
            last_snapped_ = w.is_snapped_ ? w.surface_id_ : 0;
            return;
        }
    }

    // ── Snap layouts and groups (#38; shared/snap_layouts.h) ──

    // Into a zone of a layout. `group`: one it joins (its screen and layout), 0: it starts
    // one. The group it's in after; 0: it can't be (a dialog, or one that isn't told its size).
    uint32_t snapIntoZone(uint32_t surface_id, uint8_t layout, uint8_t zone, uint32_t group) noexcept {
        if (!shared::snaps::known(layout, zone)) return 0;
        auto& wins = workspaces_[active_workspace_].windows_;
        const auto it = std::find_if(wins.begin(), wins.end(), [&](const Window& w) { return w.surface_id_ == surface_id; });
        if (it == wins.end() || !isAppWindow(*it) || !it->resizes_ || it->toplevel_parent_id_ != 0) return 0;
        uint32_t on = it->output_idx_;
        if (group) {
            const auto mate = std::find_if(wins.begin(), wins.end(), [&](const Window& w) {
                return w.snap_group_ == group && w.surface_id_ != surface_id && isAppWindow(w) && !w.is_minimized_;
            });
            if (mate == wins.end() || mate->snap_layout_ != layout) group = 0;
            else on = mate->output_idx_;
        }
        Window& w = *it;
        if (w.is_fullscreen_) leaveFullscreen(w);
        if (!w.is_maximized_ && !w.is_snapped_) w.restore_rect_ = {w.position_, w.size_};
        const snap::Frame f = zoneFrame(layout, zone, on);
        w.output_idx_ = on;
        w.placeFrame(f.x, f.y, f.w, f.h);
        w.is_maximized_ = false;
        w.is_snapped_   = true;
        w.snap_group_   = group ? group : ++last_group_;
        w.snap_layout_  = layout;
        w.snap_zone_    = zone;
        return w.snap_group_;
    }

    // What could fill the first zone a group has left: none where it's full, or where
    // there's no other window that could.
    struct Assist { uint32_t group_; uint8_t layout_, zone_; snap::Frame frame_; std::vector<uint32_t> ids_; };
    [[nodiscard]] std::optional<Assist> assistFor(uint32_t group) const {
        if (!group) return std::nullopt;
        uint32_t taken = 0, on = 0;
        int layout = -1;
        for (const auto& w : workspaces_[active_workspace_].windows_)
            if (w.snap_group_ == group && isAppWindow(w) && !w.is_minimized_) {
                taken |= 1u << w.snap_zone_;
                layout = w.snap_layout_;
                on = w.output_idx_;
            }
        if (layout < 0) return std::nullopt;
        const auto rest = shared::snaps::left(static_cast<uint8_t>(layout), taken);
        if (rest.empty()) return std::nullopt;
        Assist a{group, static_cast<uint8_t>(layout), rest.front(), zoneFrame(static_cast<uint8_t>(layout), rest.front(), on), {}};
        for (const Window* w : openWindows())
            if (w->snap_group_ != group && w->resizes_ && w->toplevel_parent_id_ == 0 && !w->is_fullscreen_) a.ids_.push_back(w->surface_id_);
        if (a.ids_.empty()) return std::nullopt;
        return a;
    }

    // Its group, and how many are in it (not minimized ones too: they come back with it).
    [[nodiscard]] uint32_t groupOf(uint32_t surface_id) const noexcept {
        for (const auto& w : workspaces_[active_workspace_].windows_) if (w.surface_id_ == surface_id) return w.snap_group_;
        return 0;
    }
    [[nodiscard]] size_t groupSize(uint32_t group) const noexcept {
        if (!group) return 0;
        const auto& wins = workspaces_[active_workspace_].windows_;
        return static_cast<size_t>(std::count_if(wins.begin(), wins.end(), [&](const Window& w) { return w.snap_group_ == group && isAppWindow(w); }));
    }

    // It and those snapped with it come to the front, minimized ones back, it in front.
    void raiseGroup(uint32_t surface_id) noexcept {
        const uint32_t group = groupOf(surface_id);
        std::vector<uint32_t> mates;
        if (group)
            for (const auto& w : workspaces_[active_workspace_].windows_)
                if (w.snap_group_ == group && w.surface_id_ != surface_id && isAppWindow(w)) mates.push_back(w.surface_id_);
        for (const uint32_t id : mates) raiseToFocus(id);
        raiseToFocus(surface_id);
    }

    // The screen a window is on, without the taskbar.
    [[nodiscard]] shared::snaps::Rect areaOf(uint32_t surface_id) const noexcept {
        uint32_t on = 0;
        for (const auto& w : workspaces_[active_workspace_].windows_) if (w.surface_id_ == surface_id) on = w.output_idx_;
        const bool known = on < outputs_.size();
        return {known ? outputs_[on].x_offset_ : 0.0f, 0.0f, known ? outputs_[on].width_ : screen_w_,
                usableHeight(known ? outputs_[on].height_ : screen_h_)};
    }

    // The one last snapped by dragging or with the keyboard (snap assist follows); once.
    [[nodiscard]] uint32_t takeLastSnapped() noexcept { return std::exchange(last_snapped_, 0u); }

    // Snapped windows resized together (Settings > Multitasking): a line between them moves
    // for all of them.
    void setResizeTogether(bool on) noexcept { resize_together_ = on; }
    // Dragged to an edge of the screen, a window snaps there (an outline shows where).
    void setDragSnaps(bool on) noexcept { drag_snaps_ = on; }

    // Where the window being dragged would go if it were let go now (an outline shows it).
    struct Landing { uint32_t surface_id_; uint32_t output_idx_; snap::Frame frame_; };
    [[nodiscard]] std::optional<Landing> landing() const noexcept {
        if (landing_ == snap::To::Nowhere) return std::nullopt;
        for (const auto& w : workspaces_[active_workspace_].windows_)
            if (w.is_dragging_) return Landing{w.surface_id_, landing_on_, snapFrame(landing_, landing_on_)};
        return std::nullopt;
    }

    // The workspace in view's app windows, the one used last first; those minimized come last.
    [[nodiscard]] std::vector<const Window*> openWindows() const {
        auto out = allWindows();
        std::erase_if(out, [this](const Window* w) { return w->desk_ != desk_; });
        return out;
    }
    // And the other workspaces' after them.
    [[nodiscard]] std::vector<const Window*> allWindows() const {
        std::vector<const Window*> out;
        const auto& wins = workspaces_[active_workspace_].windows_;
        for (auto it = wins.rbegin(); it != wins.rend(); ++it)
            if (isAppWindow(*it) && !it->tab_hidden_) out.push_back(&*it);   // (a tab group: one)
        std::ranges::stable_partition(out, [this](const Window* w) { return w->desk_ == desk_; });
        return out;
    }

    // ── Workspaces ──
    [[nodiscard]] uint8_t desk() const noexcept { return desk_; }
    // That one in view: its windows as they were, the others' put aside. False: it was already,
    // or there's none such.
    bool goToDesk(uint8_t to) noexcept {
        if (to >= kDesks || to == desk_) return false;
        endDrag();
        endResize();
        desk_ = to;
        for (auto& w : workspaces_[active_workspace_].windows_)
            if (onDesks(w) && !w.tab_hidden_) putAsideOrBack(w);
        updateLayout();
        return true;
    }
    // A window, with its dialogs, moved to another workspace. (It's not in view then, till that is.)
    bool moveToDesk(uint32_t surface_id, uint8_t to) noexcept {
        if (to >= kDesks) return false;
        auto& wins = workspaces_[active_workspace_].windows_;
        const auto it = std::ranges::find(wins, surface_id, &Window::surface_id_);
        if (it == wins.end() || !isAppWindow(*it) || !onDesks(*it) || it->desk_ == to) return false;
        it->snap_group_ = 0;                                // (those beside it stay)
        for (auto& w : wins)
            if (onDesks(w) && (w.surface_id_ == surface_id || w.toplevel_parent_id_ == surface_id)) {
                w.desk_ = to;
                if (!w.tab_hidden_) putAsideOrBack(w);
            }
        updateLayout();
        return true;
    }

    [[nodiscard]] bool isOpen(uint32_t surface_id) const noexcept {
        const auto& wins = workspaces_[active_workspace_].windows_;
        return std::any_of(wins.begin(), wins.end(), [&](const Window& w) { return w.surface_id_ == surface_id && isAppWindow(w); });
    }

    // Small pictures of windows, drawn over the shell where it says.
    struct Picture { uint32_t surface_id_; float x_, y_, w_, h_; };
    void setPictures(std::vector<Picture> pictures) noexcept { pictures_ = std::move(pictures); }

    // The desktop's popups (its menus, its rename and "Open with" cards), lifted over the
    // windows (#39): those parts of the desktop's surface are drawn again above them, and
    // the pointer there is the desktop's. Kept inside its surface; cleared when it goes.
    struct Lift { float x_, y_, w_, h_; };
    void setLifts(std::vector<Lift> lifts) noexcept {
        lifts_.clear();
        dropped_.clear();
        const Window* d = nullptr;
        for (const auto& w : workspaces_[active_workspace_].windows_)
            if (w.surface_id_ == kDesktopId) d = &w;
        if (!d) return;
        const float x0 = d->position_.x_, y0 = d->position_.y_, x1 = x0 + d->size_.width_, y1 = y0 + d->size_.height_;
        for (const Lift& l : lifts) {           // (in its surface's coordinates)
            const float ax = std::max(x0 + l.x_, x0), ay = std::max(y0 + l.y_, y0);
            const float bx = std::min(x0 + l.x_ + l.w_, x1), by = std::min(y0 + l.y_ + l.h_, y1);
            if (bx > ax && by > ay && lifts_.size() < kMaxLifts) lifts_.push_back({ax, ay, bx - ax, by - ay});
        }
    }
    // Under the windows again. One the desktop doesn't close (a question that stays until it's
    // answered) is still there, on the bare desktop, until the desktop says otherwise.
    void dropLifts() noexcept { dropped_ = std::exchange(lifts_, {}); }
    void liftAgain() noexcept { if (lifts_.empty()) lifts_ = std::exchange(dropped_, {}); }
    [[nodiscard]] bool lifted(xkit::Offset p) const noexcept { return within(lifts_, p); }
    [[nodiscard]] bool droppedAt(xkit::Offset p) const noexcept { return within(dropped_, p); }
    [[nodiscard]] const std::vector<Lift>& lifts() const noexcept { return lifts_; }
    [[nodiscard]] const std::vector<Picture>& pictures() const noexcept { return pictures_; }

    // Restore a window from maximised or snapped state to its pre-snap size.
    void restoreWindow(uint32_t surface_id) noexcept {
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ != surface_id || w.is_shell_ || w.layer_ >= 0) continue;
            if (w.is_fullscreen_) { leaveFullscreen(w); return; }
            if (w.restore_rect_.size_.width_ > 0.0f) {
                w.target_position_ = w.restore_rect_.position_;
                w.sizeTo(w.restore_rect_.size_);
            }
            w.is_maximized_ = false;
            w.is_snapped_   = false;
            w.snap_group_   = 0;
            return;
        }
    }

    // Move a window to a specific output (keyboard shortcut / API).
    // Super+Shift+Left/Right: onto another screen, as it was on this one: full-screen,
    // maximized or snapped there the same way, otherwise where it was on this one, and fitted
    // (a maximized window came over at +50,+78 with its old size, hanging off the screen,
    // and not maximized any more; a snapped one kept its half's size but not its place).
    void moveWindowToOutput(uint32_t surface_id, uint32_t output_idx) noexcept {
        if (output_idx >= outputs_.size()) return;
        for (auto& w : workspaces_[active_workspace_].windows_) {
            if (w.surface_id_ != surface_id || w.is_shell_ || w.output_idx_ == output_idx) continue;
            const uint32_t from = w.output_idx_;
            const OutputInfo& to = outputs_[output_idx];
            const float from_x = from < outputs_.size() ? outputs_[from].x_offset_ : 0.0f;
            // Which half or quarter it's in on this screen, if it's snapped (not by a layout).
            snap::To half = snap::To::Nowhere;
            if (w.is_snapped_ && !w.is_maximized_)
                for (const snap::To t : {snap::To::Left, snap::To::Right, snap::To::TopLeft, snap::To::TopRight, snap::To::BottomLeft, snap::To::BottomRight}) {
                    Window there = w;
                    const snap::Frame f = snapFrame(t, from);
                    there.placeFrame(f.x, f.y, f.w, f.h);
                    if (std::fabs(there.target_position_.x_ - w.target_position_.x_) < 2.0f && std::fabs(there.target_position_.y_ - w.target_position_.y_) < 2.0f &&
                        std::fabs(there.target_size_.width_ - w.target_size_.width_) < 2.0f && std::fabs(there.target_size_.height_ - w.target_size_.height_) < 2.0f) { half = t; break; }
                }
            const uint8_t layout = w.snap_layout_, zone = w.snap_zone_;
            const bool zoned = w.is_snapped_ && half == snap::To::Nowhere && w.snap_group_ && shared::snaps::known(layout, zone);
            w.output_idx_ = output_idx;
            w.damage_full_ = true;
            w.snap_group_ = 0;                          // (its group stays on the other screen)
            // Where it goes back to, moved along and fitted too.
            const float bar = w.barAbove();
            const auto fitted = [&](xkit::Offset at, xkit::Size size) {
                at.x_ += to.x_offset_ - from_x;
                if (w.resizes_) size = {std::min(size.width_, to.width_), std::min(size.height_, std::max(200.0f, usableHeight(to.height_) - bar))};
                at = {std::clamp(at.x_, to.x_offset_, std::max(to.x_offset_, to.x_offset_ + to.width_ - size.width_)),
                      std::clamp(at.y_, bar, std::max(bar, usableHeight(to.height_) - size.height_))};
                return std::pair{at, size};
            };
            std::tie(w.restore_rect_.position_, w.restore_rect_.size_) = fitted(w.restore_rect_.position_, w.restore_rect_.size_);
            std::tie(w.windowed_.position_, w.windowed_.size_) = fitted(w.windowed_.position_, w.windowed_.size_);
            if (w.is_fullscreen_) { cover(w); continue; }
            if (w.is_maximized_ || half != snap::To::Nowhere || zoned) {
                const snap::Frame f = zoned ? zoneFrame(layout, zone, output_idx) : snapFrame(w.is_maximized_ ? snap::To::Whole : half, output_idx);
                w.placeFrame(f.x, f.y, f.w, f.h);
                continue;
            }
            w.is_snapped_ = false;                      // (snapped some way it can't be there)
            std::tie(w.target_position_, w.target_size_) = fitted(w.target_position_, w.target_size_);
        }
        updateLayout();
    }

    [[nodiscard]] const std::vector<OutputInfo>& outputLayout() const noexcept { return outputs_; }

    // Returns the output index for a surface, searching all workspaces.
    [[nodiscard]] uint32_t getWindowOutput(uint32_t surface_id) const noexcept {
        for (const auto& ws : workspaces_) {
            for (const auto& w : ws.windows_) {
                if (w.surface_id_ == surface_id) return w.output_idx_;
            }
        }
        return 0;
    }

    [[nodiscard]] std::string windowTitle(uint32_t surface_id) const noexcept {
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) return w.title_;
        return {};
    }

    // Whether that changed it.
    bool setWindowBadge(uint32_t surface_id, uint32_t count) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) return std::exchange(w.badge_, count) != count;
        return false;
    }
    void setWindowTitle(uint32_t surface_id, const std::string& title) noexcept {
        for (auto& ws : workspaces_) {
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == surface_id) {
                    if (w.title_ != title) w.gen_ = ++next_gen_;
                    w.title_ = title;
                    return;
                }
            }
        }
    }

    // A window carrying on from another (the Browser going on to another site in a new
    // process): it takes that one's place, size and state, and shows at once, not
    // fading in over it. The size it now has, for the client to be told; nothing if
    // either isn't a window here.
    std::optional<xkit::Size> takePlaceOf(uint32_t surface_id, uint32_t old_id) noexcept {
        const Window* old = nullptr;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == old_id && !w.is_subsurface_ && !w.is_shell_) old = &w;
        if (!old) return std::nullopt;
        const Window from = *old;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id || w.is_subsurface_ || w.is_shell_) continue;
                w.position_ = w.target_position_ = from.target_position_;
                w.size_ = w.target_size_ = from.target_size_;
                w.restore_rect_.position_ = from.restore_rect_.position_;
                w.restore_rect_.size_ = from.restore_rect_.size_;
                w.is_maximized_ = from.is_maximized_;
                w.output_idx_ = from.output_idx_;
                w.opacity_ = w.target_opacity_ = 1.0f;
                w.scale_ = w.target_scale_ = 1.0f;   // (not opening: it's the same window to see)
                w.desk_ = from.desk_;
                putAsideOrBack(w);
                return w.target_size_;
            }
        return std::nullopt;
    }

    // A window not shown yet (opacity 0), till it's put in another's place: it's drawing
    // for that place first (see swapWhenDrawn in compositor_state.h).
    void holdBack(uint32_t surface_id) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id && !w.is_subsurface_ && !w.is_shell_) w.opacity_ = w.target_opacity_ = 0.0f;
    }

    // Held back for nothing after all: it opens as a window does.
    void releaseHold(uint32_t surface_id) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_)
                if (w.surface_id_ == surface_id && !w.is_subsurface_ && !w.is_shell_ && !w.is_minimized_) w.target_opacity_ = 1.0f;
    }

    // A new tab that stays behind `old_id`: its place, size and state, and not shown till
    // it's asked for. The size it now has; nothing if either isn't a window here.
    std::optional<xkit::Size> putTabBehind(uint32_t surface_id, uint32_t old_id) noexcept {
        const auto size = takePlaceOf(surface_id, old_id);
        if (!size) return size;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ != surface_id) continue;
                w.is_minimized_ = w.tab_hidden_ = true;
                w.aside_ = false;
                w.opacity_ = w.target_opacity_ = 0.0f;
            }
        return size;
    }

    // Another tab of a group shown: `surface_id` at once where `old_id` is (its place, size
    // and state), and `old_id` hidden behind it at once.
    std::optional<xkit::Size> showTabInPlaceOf(uint32_t surface_id, uint32_t old_id) noexcept {
        const auto size = takePlaceOf(surface_id, old_id);
        if (!size) return size;
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.surface_id_ == surface_id) {
                    w.is_minimized_ = w.tab_hidden_ = w.aside_ = false;
                    w.scale_ = w.target_scale_ = 1.0f;
                    putAsideOrBack(w);
                }
                if (w.surface_id_ == old_id) {
                    w.is_minimized_ = w.tab_hidden_ = true;
                    w.aside_ = false;
                    w.opacity_ = w.target_opacity_ = 0.0f;
                }
            }
        return size;
    }

    // The tab in front is about to go by itself (its process ended): `surface_id` has its
    // place as showTabInPlaceOf gives it, among the other windows too, minimized if it was.
    std::optional<xkit::Size> inheritPlaceOf(uint32_t surface_id, uint32_t old_id) noexcept {
        bool minimized = false;
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == old_id) minimized = w.is_minimized_;
        const auto size = showTabInPlaceOf(surface_id, old_id);
        if (!size) return size;
        for (auto& ws : workspaces_) {
            auto& wins = ws.windows_;
            const auto at = [&](uint32_t id) { return std::ranges::find(wins, id, &Window::surface_id_); };
            const auto heir = at(surface_id), old = at(old_id);
            if (heir == wins.end()) continue;
            if (minimized) {
                heir->is_minimized_ = true;
                heir->opacity_ = heir->target_opacity_ = 0.0f;
                heir->scale_ = heir->target_scale_ = kMinimizedScale;
            }
            if (old == wins.end()) continue;
            if (heir < old) std::rotate(heir, heir + 1, old + 1);
            else std::rotate(old + 1, heir, heir + 1);
        }
        return size;
    }

    // Each app's window that has drawn, and whether it can be seen: not minimized (and faded
    // out) nor behind others, or shown small by the shell. Not the tabs behind another, told
    // as they're swapped; and one with the whole screen always counts (told it's hidden, the
    // Browser gives it up).
    [[nodiscard]] std::vector<std::pair<uint32_t, bool>> seenWindows() const;

    // A tab behind the one shown of its group.
    [[nodiscard]] bool isTabHidden(uint32_t surface_id) const noexcept {
        for (const auto& ws : workspaces_)
            for (const auto& w : ws.windows_)
                if (w.surface_id_ == surface_id) return w.tab_hidden_;
        return false;
    }

    // Apply committed xdg_surface.set_window_geometry. Called from xserver on FrameReady
    // when geom_w > 0. Propagates to all workspaces so the render offset is consistent.
    void setWindowGeometry(uint32_t surface_id, int32_t x, int32_t y, int32_t w, int32_t h) noexcept {
        for (auto& ws : workspaces_) {
            for (auto& win : ws.windows_) {
                if (win.surface_id_ == surface_id) {
                    win.geom_x_ = x; win.geom_y_ = y;
                    win.geom_w_ = w; win.geom_h_ = h;
                }
            }
        }
    }

    float scene_offset_{0.0f};
    float target_scene_offset_{0.0f};
    float scene_velocity_{0.0f};

    // An app's own window on the workspace in view (assistant_look.h), or none.
    [[nodiscard]] const Window* appWindow(uint32_t surface_id) const noexcept {
        for (const Window& w : workspaces_[active_workspace_].windows_)
            if (w.surface_id_ == surface_id) return isAppWindow(w) ? &w : nullptr;
        return nullptr;
    }

private:
    uint32_t next_gen_ = 0;

    static constexpr int kDeepest = 32;            // (menus of menus, dialogs of dialogs)
    static constexpr int kWindowLevel = 20;
    // How high it's drawn, whatever's been used last: background(0) → bottom(1) → normal(-1)
    // → top(2) → shell → overlay(3). A window's parts are as high as it is.
    [[nodiscard]] int level(const Window& one) const noexcept {
        const auto part = partOf(one);
        const Window& w = part ? *part->window : one;
        if (cover_) {                              // over the shell, with its dialogs
            const auto& wins = workspaces_[active_workspace_].windows_;
            const Window* up = &w;
            for (int deep = 0; up && deep < kDeepest; ++deep) {
                if (up->is_fullscreen_ && up->surface_id_ == cover_) return 45;
                const auto it = up->toplevel_parent_id_ ? std::ranges::find(wins, up->toplevel_parent_id_, &Window::surface_id_) : wins.end();
                up = it == wins.end() ? nullptr : &*it;
            }
        }
        if (w.layer_ == 0) return 0;
        if (w.layer_ == 1) return 10;
        if (w.layer_ == 2) return 30;
        // 998 = kLockSurfaceId: the lock screen sits above everything (desktop shell, apps,
        // overlays) while locked. 997: the desktop's icons, under every window (#39).
        if (w.is_shell_)   return w.surface_id_ == 998 ? 60 : w.surface_id_ == kDesktopId ? 5 : 40;
        if (w.layer_ == 3) return 50;
        return kWindowLevel;
    }

    // What can be pointed at, the topmost first: app windows and what hangs on windows.
    // `at`: its corner. `held`: the dialog of its own that's to be answered first (0: none).
    struct Pointed { const Window* w; xkit::Offset at; uint32_t held; };
    [[nodiscard]] std::vector<Pointed> pointable() const {
        const auto shown = [](const Window& w) { return !w.is_minimized_ && w.target_opacity_ > 0.0f; };   // (not one that isn't shown yet: holdBack)
        const auto& wins = workspaces_[active_workspace_].windows_;
        std::vector<std::pair<uint32_t, uint32_t>> held;       // a window, its dialog
        for (const auto& m : wins) {
            if (!m.is_modal_ || !shown(m)) continue;
            uint32_t up = m.toplevel_parent_id_;
            for (int deep = 0; up && up != m.surface_id_ && deep < kDeepest; ++deep) {
                held.emplace_back(up, m.surface_id_);
                const auto it = std::ranges::find(wins, up, &Window::surface_id_);
                up = it == wins.end() ? 0u : it->toplevel_parent_id_;
            }
        }
        auto all = stacked();
        std::vector<Pointed> out;
        out.reserve(all.size());
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            const Window& w = **it;
            const auto part = partOf(w);
            if (!part || w.is_shell_ || w.layer_ >= 0 || !shown(w) || !shown(*part->window)) continue;
            const auto by = std::ranges::find(held, part->window->surface_id_, &std::pair<uint32_t, uint32_t>::first);
            out.push_back({&w, {part->window->position_.x_ + part->by.x_, part->window->position_.y_ + part->by.y_},
                           by == held.end() ? 0u : by->second});
        }
        return out;
    }
    [[nodiscard]] static bool within(const Window& w, xkit::Offset at, xkit::Offset p) noexcept {
        return p.x_ >= at.x_ && p.x_ <= at.x_ + w.content().width_ &&
               p.y_ >= at.y_ - w.barAbove() && p.y_ <= at.y_ + w.content().height_;
    }

    // As things of the shell's, right above it: the windows' own frames, drawn small.
    void addPictures(std::vector<Window>& drawn) const {
        const auto above = std::find_if(drawn.begin(), drawn.end(), [](const Window& w) { return w.surface_id_ == 999u; });
        if (above == drawn.end()) return;
        std::vector<Window> small;
        uint32_t id = kPictureIds;
        for (const Picture& p : pictures_) {
            const auto& wins = workspaces_[active_workspace_].windows_;      // (on any screen)
            const auto of = std::find_if(wins.begin(), wins.end(), [&](const Window& w) { return w.surface_id_ == p.surface_id_ && isAppWindow(w); });
            if (of == wins.end()) continue;
            const bool geom = of->geom_w_ > 0 && of->geom_h_ > 0;
            const float w = geom ? static_cast<float>(of->geom_w_) : of->size_.width_, h = geom ? static_cast<float>(of->geom_h_) : of->size_.height_;
            if (w <= 0.0f || h <= 0.0f) continue;
            const float by = std::min(p.w_ / w, p.h_ / h);      // whole, in the middle
            const float x = p.x_ + (p.w_ - w * by) * 0.5f, y = p.y_ + (p.h_ - h * by) * 0.5f;
            const auto add = [&](const Window& from, float dx, float dy) {
                Window s = from;
                s.surface_id_ = id++;
                s.position_ = s.target_position_ = {x + dx * by, y + dy * by};
                s.size_ = s.target_size_ = {from.size_.width_ * by, from.size_.height_ * by};
                s.geom_x_ = s.geom_y_ = s.geom_w_ = s.geom_h_ = 0;
                s.scale_ = s.opacity_ = 1.0f;
                s.own_bar_ = 0.0f;
                s.is_shell_ = true;                             // (no frame, and it doesn't move with the scene)
                s.is_minimized_ = s.is_maximized_ = false;
                small.push_back(std::move(s));
            };
            add(*of, geom ? -static_cast<float>(of->geom_x_) : 0.0f, geom ? -static_cast<float>(of->geom_y_) : 0.0f);
            for (const Window& w2 : wins)
                if (w2.is_subsurface_ && w2.parent_id_ == of->surface_id_) add(w2, w2.sub_x_, w2.sub_y_);
        }
        drawn.insert(above + 1, std::make_move_iterator(small.begin()), std::make_move_iterator(small.end()));
    }
    // Over the app windows and their own popups, under the shell and the lock screen.
    void addLifts(std::vector<Window>& drawn) const {
        const auto d = std::find_if(drawn.begin(), drawn.end(), [](const Window& w) { return w.surface_id_ == kDesktopId && w.is_shell_; });
        if (d == drawn.end()) return;
        const Window desk = *d;
        const auto above = std::find_if(drawn.begin(), drawn.end(), [&](const Window& w) {
            return (w.is_shell_ && w.surface_id_ != kDesktopId) || w.layer_ == 3 || (w.is_fullscreen_ && w.surface_id_ == cover_); });
        std::vector<Window> up;
        uint32_t id = kLiftIds;
        for (const Lift& l : lifts_) {
            Window s = desk;
            s.surface_id_ = id++;
            s.clip_x_ = l.x_; s.clip_y_ = l.y_; s.clip_w_ = l.w_; s.clip_h_ = l.h_;
            up.push_back(std::move(s));
        }
        drawn.insert(above, std::make_move_iterator(up.begin()), std::make_move_iterator(up.end()));
    }
    static constexpr uint32_t kDesktopId = 997;                 // shared::kDesktopSurfaceId
    static constexpr uint32_t kLiftIds = 0xFFE00000u;           // (no client's surface has one)
    static constexpr size_t kMaxLifts = 8;
    std::vector<Lift> lifts_, dropped_;
    static bool within(const std::vector<Lift>& in, xkit::Offset p) noexcept {
        return std::any_of(in.begin(), in.end(), [&](const Lift& l) {
            return p.x_ >= l.x_ && p.y_ >= l.y_ && p.x_ < l.x_ + l.w_ && p.y_ < l.y_ + l.h_; });
    }
    static constexpr uint32_t kPictureIds = 0xFFF00000u;        // (no client's surface has one)
    std::vector<Picture> pictures_;
    std::vector<Window> fading_;
    std::unordered_map<uint32_t, xkit::Offset> taskbar_spots_;
    bool reduce_motion_{false};

    [[nodiscard]] snap::Frame snapFrame(snap::To to, uint32_t output_idx) const noexcept {
        const bool known = output_idx < outputs_.size();
        snap::Frame f = snap::frame(to, known ? outputs_[output_idx].width_ : screen_w_, usableHeight(known ? outputs_[output_idx].height_ : screen_h_));
        if (known) f.x += outputs_[output_idx].x_offset_;
        return f;
    }
    // A zone of a layout on an output, title bar included.
    [[nodiscard]] snap::Frame zoneFrame(uint8_t layout, uint8_t zone, uint32_t output_idx) const noexcept {
        const bool known = output_idx < outputs_.size();
        const float x = known ? outputs_[output_idx].x_offset_ : 0.0f;
        const float wide = known ? outputs_[output_idx].width_ : screen_w_;
        const float high = usableHeight(known ? outputs_[output_idx].height_ : screen_h_);
        const auto r = shared::snaps::place(shared::snaps::kAll[layout].zones[zone], {x, 0, wide, high});
        return {r.x, r.y, r.w, r.h};
    }
    // Snapped by dragging or with the keyboard: a group of its own, or none (maximized).
    void joinNewGroup(Window& w, snap::To to) noexcept {
        uint8_t layout = 0, zone = 0;
        if (!w.is_snapped_ || !snap::zoneOf(to, layout, zone)) { w.snap_group_ = 0; return; }
        w.snap_group_ = ++last_group_;
        w.snap_layout_ = layout;
        w.snap_zone_ = zone;
    }
    uint32_t last_group_{0}, last_snapped_{0};
    bool resize_together_{true}, drag_snaps_{true};
    // Those whose edges move with the one being resized: which of its edges each follows
    // ('r', 'l', 'b'), which of their own moves (4 left, 8 right, 1 top, 2 bottom), and
    // their frame as it began.
    struct Partner { uint32_t id; char by; uint8_t moves; float x, y, w, h; };
    std::vector<Partner> partners_;
    snap::To landing_{snap::To::Nowhere};
    uint32_t landing_on_{0};
    bool drag_far_{false};

    uint32_t cover_{0};
    void cover(Window& w) noexcept {
        float x = 0.0f, width = screen_w_, height = screen_h_;
        if (w.output_idx_ < outputs_.size()) {
            x = outputs_[w.output_idx_].x_offset_;
            width = outputs_[w.output_idx_].width_;
            height = outputs_[w.output_idx_].height_;
        }
        w.target_position_ = {x, 0.0f};
        w.sizeTo({width, height});
    }
    // Maximized: all of its output, but for the taskbar.
    void fill(Window& w) noexcept {
        float x = 0.0f, width = screen_w_, height = screen_h_;
        if (w.output_idx_ < outputs_.size()) {
            x = outputs_[w.output_idx_].x_offset_;
            width = outputs_[w.output_idx_].width_;
            height = outputs_[w.output_idx_].height_;
        }
        w.placeFrame(x, 0.0f, width, usableHeight(height));
    }
    // How it is, for its client, which is being told.
    static uint32_t tellIs(Window& w) noexcept {
        if (!w.asks_) return 0;
        w.told_is_ = w.is();
        return shared::kWindowIs | w.told_is_;
    }
    static void leaveFullscreen(Window& w) noexcept {
        w.is_fullscreen_ = false;
        w.target_position_ = w.windowed_.position_;
        w.sizeTo(w.windowed_.size_);
    }
    // How tall the frame of a window that fills its output is: down to the shell's dock.
    [[nodiscard]] static float usableHeight(float out_h) noexcept {
        return std::max(120.0f + kTitleBarHeight, out_h - kDockHeight);
    }

    // A size as a client's told it: whole pixels, and one a buffer can have.
    [[nodiscard]] static uint32_t toldSize(float v) noexcept {
        return static_cast<uint32_t>(std::lround(std::clamp(v, 64.0f, 16384.0f)));
    }

    // Returns the index of the output that contains global x coordinate.
    // The windows of a monitor that's gone: onto the first screen, as far as they fit on it.
    void bringBack(Window& w, const OutputInfo* was) noexcept {
        const float from = was ? was->x_offset_ : 0.0f;
        w.away_ = {};
        if (was && was->monitor_ && !w.is_dragging_ && !w.is_resizing_) {
            const auto rect = [from](const xkit::Offset& at, const xkit::Size& size) { return Window::Rect{{at.x_ - from, at.y_}, size}; };
            w.away_ = {was->monitor_, rect(w.target_position_, w.target_size_), rect(w.restore_rect_.position_, w.restore_rect_.size_),
                       rect(w.windowed_.position_, w.windowed_.size_), {}, w.is_maximized_, w.is_snapped_, w.is_fullscreen_};
        }
        fitFirst(w, from);
        w.away_.put = {w.target_position_, w.target_size_};
    }
    // The screens side by side, the first one's left edge at 0 whichever side the second is on.
    void placeOutputs() noexcept {
        float x = 0.0f;
        for (auto& o : outputs_) { o.x_offset_ = x; x += o.width_; }
        if (second_left_ && outputs_.size() > 1) outputs_[1].x_offset_ = -outputs_[1].width_;
        if (!outputs_.empty()) { screen_w_ = outputs_[0].width_; screen_h_ = outputs_[0].height_; }
    }
    // The outputs were `before`: each window goes with its screen, by which one that is and
    // not by its number (the main one is the first), or comes back from one that's gone.
    void followOutputs(const std::vector<OutputInfo>& before) noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (w.is_shell_ || w.is_subsurface_) continue;
                const OutputInfo* was = w.output_idx_ < before.size() ? &before[w.output_idx_] : nullptr;
                size_t now = w.output_idx_;
                if (was && was->monitor_) {
                    const auto it = std::ranges::find(outputs_, was->monitor_, &OutputInfo::monitor_);
                    if (it != outputs_.end()) now = static_cast<size_t>(it - outputs_.begin());
                    else if (now >= outputs_.size() || outputs_[now].monitor_) now = outputs_.size();
                }
                if (now >= outputs_.size()) { bringBack(w, was); continue; }
                const float by = outputs_[now].x_offset_ - (was ? was->x_offset_ : outputs_[now].x_offset_);
                if (now == w.output_idx_ && by == 0.0f) continue;
                w.output_idx_ = static_cast<uint32_t>(now);
                w.damage_full_ = true;
                for (float* x : {&w.position_.x_, &w.target_position_.x_, &w.restore_rect_.position_.x_, &w.windowed_.position_.x_}) *x += by;
            }
    }
    // Onto the first screen, from one that began at `from`.
    void fitFirst(Window& w, float from) noexcept {
        w.output_idx_ = 0;
        w.damage_full_ = true;
        for (float* x : {&w.position_.x_, &w.target_position_.x_, &w.restore_rect_.position_.x_, &w.windowed_.position_.x_}) *x -= from;
        if (w.is_maximized_) {
            const snap::Frame f = snapFrame(snap::To::Whole, 0);
            w.placeFrame(f.x, f.y, f.w, f.h);
            return;
        }
        if (w.is_fullscreen_) { cover(w); return; }
        const float bar = w.barAbove();
        if (w.resizes_)
            w.target_size_ = {std::min(w.target_size_.width_, screen_w_), std::min(w.target_size_.height_, std::max(200.0f, screen_h_ - bar))};
        w.target_position_ = {std::clamp(w.target_position_.x_, 0.0f, std::max(0.0f, screen_w_ - w.target_size_.width_)),
                              std::clamp(w.target_position_.y_, bar, std::max(bar, screen_h_ - w.target_size_.height_))};
    }
    // Windows of a monitor that's back go back to it, unless they were moved since, sized or
    // closed: as they were there, if it still has the room.
    void sendAway() noexcept {
        for (auto& ws : workspaces_)
            for (auto& w : ws.windows_) {
                if (!w.away_.monitor) continue;
                const auto to = std::ranges::find(outputs_, w.away_.monitor, &OutputInfo::monitor_);
                if (to == outputs_.end()) continue;
                const auto a = std::exchange(w.away_, {});
                const auto same = [](float x, float y) { return std::fabs(x - y) < 1.0f; };
                if (w.output_idx_ != 0 || w.is_dragging_ || w.is_resizing_ || w.is_maximized_ != a.maximized || w.is_fullscreen_ != a.fullscreen ||
                    !same(w.target_position_.x_, a.put.at.x_) || !same(w.target_position_.y_, a.put.at.y_) ||
                    !same(w.target_size_.width_, a.put.size.width_) || !same(w.target_size_.height_, a.put.size.height_)) continue;
                const float left = to->x_offset_;
                w.output_idx_ = static_cast<uint32_t>(to - outputs_.begin());
                w.damage_full_ = true;
                w.is_snapped_ = a.snapped;
                w.restore_rect_ = {{a.restore.at.x_ + left, a.restore.at.y_}, a.restore.size};
                w.windowed_ = {{a.windowed.at.x_ + left, a.windowed.at.y_}, a.windowed.size};
                if (w.is_fullscreen_) { cover(w); continue; }
                if (w.is_maximized_) {
                    const snap::Frame f = snapFrame(snap::To::Whole, w.output_idx_);
                    w.placeFrame(f.x, f.y, f.w, f.h);
                    continue;
                }
                const float bar = w.barAbove();
                if (w.resizes_) w.target_size_ = {std::min(a.was.size.width_, to->width_), std::min(a.was.size.height_, to->height_ - bar)};
                w.target_position_ = {left + std::clamp(a.was.at.x_, 0.0f, std::max(0.0f, to->width_ - w.target_size_.width_)),
                                      std::clamp(a.was.at.y_, bar, std::max(bar, to->height_ - w.target_size_.height_))};
            }
    }

    void updateLayout() noexcept {
        workspaces_[active_workspace_].applyTiling(outputs_);
    }

    [[nodiscard]] static bool isAppWindow(const Window& w) noexcept {
        return !w.is_shell_ && !w.is_subsurface_ && w.layer_ < 0 && w.toplevel_parent_id_ == 0;
    }
    // A place is the same whoever draws the title bar: what's below a bar of ours.
    // (Kept as its content's, a window with its own bar opened higher each time.)
    [[nodiscard]] static place::Place placeOf(const Window& w, const xkit::Offset& at, const xkit::Size& size) noexcept {
        const float inside = kTitleBarHeight - w.barAbove();
        return {at.x_, at.y_ + inside, size.width_, size.height_ - inside, w.is_maximized_};
    }
    // (Where tiling or the overview put it isn't where the user did.)
    void tellPlace(const Workspace& ws, const Window& w) const noexcept {
        if (!on_place_ || w.app_.empty() || !isAppWindow(w) || ws.layout_mode_ != LayoutMode::Floating) return;
        if (w.is_fullscreen_ && !w.is_maximized_) {
            auto p = placeOf(w, w.windowed_.position_, w.windowed_.size_);
            p.maximized = false;
            on_place_(w.app_, p);
            return;
        }
        on_place_(w.app_, w.is_maximized_ ? placeOf(w, w.restore_rect_.position_, w.restore_rect_.size_)
                                          : placeOf(w, w.target_position_, w.sizeWanted()));
    }
    std::function<void(const std::string&, const place::Place&)> on_place_;

    // What's on one workspace: an app's window or its dialog, not the shell or the desktop's icons.
    [[nodiscard]] static bool onDesks(const Window& w) noexcept {
        return !w.is_shell_ && !w.is_subsurface_ && w.layer_ < 0 && w.surface_id_ != kDesktopId;
    }
    // At once: a workspace is there or not, it doesn't fade.
    void putAsideOrBack(Window& w) const noexcept {
        if (w.desk_ != desk_ && !w.is_minimized_) {
            w.is_minimized_ = w.aside_ = true;
            w.opacity_ = w.target_opacity_ = 0.0f;
        } else if (w.desk_ == desk_ && w.aside_) {
            w.is_minimized_ = w.aside_ = false;
            w.opacity_ = w.target_opacity_ = 1.0f;
            w.scale_ = w.target_scale_ = 1.0f;
            w.damage_full_ = true;
        }
    }
    // A dialog is where its window is.
    void followDesk(uint32_t child_id, uint32_t parent_id) noexcept {
        auto& wins = workspaces_[active_workspace_].windows_;
        const auto parent = std::ranges::find(wins, parent_id, &Window::surface_id_), child = std::ranges::find(wins, child_id, &Window::surface_id_);
        if (parent == wins.end() || child == wins.end() || !onDesks(*parent) || !onDesks(*child)) return;
        child->desk_ = parent->desk_;
        putAsideOrBack(*child);
    }
    uint8_t desk_{0};

    std::vector<Workspace> workspaces_;
    size_t active_workspace_{0};
    float screen_w_{1920}, screen_h_{1080};
    float cursor_x_{960}, cursor_y_{540};

    std::vector<OutputInfo> outputs_;
    bool second_left_{false};       // the second screen is to the left of the first
    std::unordered_map<uint64_t, float> monitor_scales_;   // of those that were here, by OutputInfo::monitor_
    std::unordered_map<uint32_t, uint32_t> pending_parents_; // child_id → parent_id before window is added
};

} // namespace fbx::xserver
