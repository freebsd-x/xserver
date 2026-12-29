#include "xserver/window_decorator.h"
#include "xrender/font_atlas.h"
#include "xrender/font_manager.h"
#include "xrender/text_shaper.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace fbx::xserver {

// ── Primitive helpers ─────────────────────────────────────────────────────────

void WindowDecorator::drawRect(VkCommandBuffer cmd,
                               float x, float y, float w, float h,
                               float r, float g, float b, float a) noexcept {
    // Solid push-constant layout (40 bytes used, pipeline_layout_flat_ supports 48):
    //   vec2 pos, vec2 size, vec2 screen_size, vec4 color
    float pc[10] = { x, y, w, h, screen_w_, screen_h_, r, g, b, a * fade_ };
    vkCmdPushConstants(cmd, solid_layout_,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, 40, pc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
}

void WindowDecorator::drawRoundedRect(VkCommandBuffer cmd,
                                      float x, float y, float w, float h, float radius,
                                      float r, float g, float b, float a, float mark) noexcept {
    if (rounded_pipeline_ == VK_NULL_HANDLE) {
        // Fallback to solid rect if rounded pipeline not yet wired up.
        if (mark != 0.0f) return;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
        drawRect(cmd, x, y, w, h, r, g, b, a);
        return;
    }
    // Rounded push-constant layout (48 bytes, matches pipeline_layout_flat_):
    //   vec2 pos, vec2 size, vec2 screen_size, float radius, float mark, vec4 color
    float pc[12] = { x, y, w, h,
                     screen_w_, screen_h_,
                     radius, mark,
                     r, g, b, a * fade_ };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rounded_pipeline_);
    vkCmdPushConstants(cmd, solid_layout_,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, 48, pc);
    vkCmdDraw(cmd, 4, 1, 0, 0);
}

void WindowDecorator::drawButtons(VkCommandBuffer cmd, float x, float by, float w, float bar_h,
                                  bool maximized, bool is_focused, bool light, TitleButton hovered) noexcept {
    const float bw = buttonWidth(w);
    const float ink = light ? 0.0f : 1.0f;
    for (TitleButton b : {TitleButton::Minimize, TitleButton::Maximize, TitleButton::Close}) {
        const float bx = x + buttonX(b, w);
        const bool hover = b == hovered;
        if (hover && b == TitleButton::Close) {
            // Red, with the window's round corner at its top right.
            const float corner = maximized ? 0.0f : kCornerRadius;
            constexpr float r = 0.769f, g = 0.169f, bl = 0.110f;   // #C42B1C
            drawRoundedRect(cmd, bx, by, bw, bar_h, corner, r, g, bl, 1.0f);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
            drawRect(cmd, bx, by, bw - corner, bar_h, r, g, bl, 1.0f);
            drawRect(cmd, bx, by + corner, bw, bar_h - corner, r, g, bl, 1.0f);
        } else if (hover) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
            drawRect(cmd, bx, by, bw, bar_h, ink, ink, ink, 0.10f);
        }
        const float mark = b == TitleButton::Minimize ? 1.0f
                         : b == TitleButton::Close    ? 4.0f
                         : maximized                  ? 3.0f : 2.0f;
        // (White on the red one; grey in a window that isn't the active one.)
        const float c = hover && b == TitleButton::Close ? 1.0f : hover || is_focused ? ink : 0.50f;
        drawRoundedRect(cmd, bx, by, bw, bar_h, 0.0f, c, c, c, 1.0f, mark);
    }
}

// ── Main decoration pass ──────────────────────────────────────────────────────

std::expected<void, DecorationError> WindowDecorator::decorate(
    VkCommandBuffer cmd,
    const Window& window,
    VkDescriptorSet /*unused*/,
    bool is_focused,
    TitleButton hovered) noexcept {

    // (Minimizing, it's drawn till it has faded into its taskbar button.)
    if (window.is_shell_ || window.is_fullscreen_ || (window.is_minimized_ && window.opacity_ < 0.02f) || window.is_subsurface_ ||
        window.layer_ >= 0 || window.own_frame_)
        return {};
    fade_ = std::clamp(window.opacity_, 0.0f, 1.0f);   // (the frame fades with what's in it)
    struct Back { float& f; ~Back() { f = 1.0f; } } back{fade_};   // (nothing else drawn faded)

    const float x    = window.position_.x_;
    const float y    = window.position_.y_;
    const float w    = window.size_.width_;
    const float h    = window.size_.height_;  // client-area height (may be 0 initially)
    const float by   = y - window.barAbove();   // title bar top

    // ── Drop shadow ───────────────────────────────────────────────────────────
    // Layered translucent rects simulating a soft Gaussian drop shadow.
    // Expanded further downward than sideways (macOS shadow offset ≈ (0, +4)).
    const float shadow_mul = is_focused ? 1.0f : 0.45f;
    const float win_h = window.barAbove() + std::max(h, 0.0f);

    struct ShadowLayer { float expand; float dy; float alpha; };
    constexpr ShadowLayer kShadows[] = {
        { 22.0f, 8.0f, 0.040f },
        { 14.0f, 5.0f, 0.075f },
        {  7.0f, 3.0f, 0.130f },
        {  3.0f, 1.5f, 0.200f },
    };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
    // Only around the window: this pass runs after its content is drawn, and a
    // shadow across the whole rect would darken what's inside.
    for (const auto& s : kShadows) {
        const float alpha = s.alpha * shadow_mul;
        const float top = by - s.expand + s.dy;
        const float bottom = by + win_h + s.expand + s.dy;
        const float left = x - s.expand, right = x + w + s.expand;
        const float outer_w = right - left;
        drawRect(cmd, left, top, outer_w, by - top, 0.0f, 0.0f, 0.0f, alpha);
        drawRect(cmd, left, by + win_h, outer_w, bottom - (by + win_h), 0.0f, 0.0f, 0.0f, alpha);
        drawRect(cmd, left, by, s.expand, win_h, 0.0f, 0.0f, 0.0f, alpha);
        drawRect(cmd, x + w, by, s.expand, win_h, 0.0f, 0.0f, 0.0f, alpha);
    }

    if (window.own_bar_ > 0.0f) {   // the rest of the bar is in its content
        drawButtons(cmd, x, by, w, window.own_bar_, window.is_maximized_, is_focused, window.bar_light_, hovered);
        return {};
    }

    // ── Title bar colour ──────────────────────────────────────────────────────
    // Active: dark cool-grey matching macOS dark mode (#303032 ≈ 0.19/0.19/0.20).
    // Inactive: noticeably dimmer (#232325).
    const float bar_r = is_focused ? 0.19f : 0.14f;
    const float bar_g = is_focused ? 0.19f : 0.14f;
    const float bar_b = is_focused ? 0.20f : 0.15f;
    const float bar_a = is_focused ? 0.97f : 0.92f;

    // ── Title bar: rounded top corners, square bottom ─────────────────────────
    // 1. Full rounded rect (provides the antialiased top curve).
    const float corner = window.is_maximized_ ? 0.0f : kCornerRadius;
    drawRoundedRect(cmd, x, by, w, kTitleBarHeight, corner,
                    bar_r, bar_g, bar_b, bar_a);
    // 2. Solid rect covering the bottom kCornerRadius pixels → squares the bottom edge.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, solid_pipeline_);
    if (corner > 0.0f)
        drawRect(cmd, x, y - corner, w, corner, bar_r, bar_g, bar_b, bar_a);

    // ── Separator line (1 px) ─────────────────────────────────────────────────
    const float sep_a = is_focused ? 0.45f : 0.22f;
    drawRect(cmd, x, y - 1.0f, w, 1.0f, 0.36f, 0.36f, 0.38f, sep_a);

    drawButtons(cmd, x, by, w, kTitleBarHeight, window.is_maximized_, is_focused, false, hovered);

    // ── Title text ────────────────────────────────────────────────────────────
    drawTitle(cmd, window, is_focused);

    return {};
}

// ── Text ──────────────────────────────────────────────────────────────────────

std::vector<xrender::ShapedGlyph> WindowDecorator::shapeLine(const std::string& text) noexcept {
    const auto* face = xrender::FontManager::getFace();
    if (!face) return {};
    const auto* emoji = xrender::FontManager::getEmojiFace();
    return xrender::TextShaper::getInstance().shapeText(
        text, face->hb_font_, face->face_id_,
        emoji ? emoji->hb_font_ : nullptr, emoji ? emoji->face_id_ : 0);
}

void WindowDecorator::drawLine(VkCommandBuffer cmd, const std::vector<xrender::ShapedGlyph>& line,
                               float x, float baseline, float size,
                               float r, float g, float b, float a) noexcept {
    if (!text_pipeline_ || !glyphs_) return;
    const float scale = size / xrender::GlyphCache::kRefSize;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, text_pipeline_);
    uint32_t bound = UINT32_MAX;
    for (const auto& glyph : line) {
        const float at = x;
        x += glyph.x_advance_ * scale;
        const auto* m = glyphs_->lookup(glyph.face_id_, glyph.glyph_index_);
        if (!m || m->width_ == 0.0f || m->page_ >= glyph_pages_.size()) continue;
        if (m->page_ != bound) {
            bound = m->page_;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, text_layout_, 0, 1,
                                    &glyph_pages_[bound], 0, nullptr);
        }
        // ui_text.vert's order: the colour first.
        const float pc[14] = {
            r, g, b, a * fade_,
            at + (m->bearing_x_ + glyph.x_offset_) * scale,
            baseline - (m->bearing_y_ + glyph.y_offset_) * scale,
            m->width_ * scale, m->height_ * scale,
            screen_w_, screen_h_,
            m->atlas_u_, m->atlas_v_, m->atlas_u2_ - m->atlas_u_, m->atlas_v2_ - m->atlas_v_
        };
        vkCmdPushConstants(cmd, text_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof pc, pc);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }
}

void WindowDecorator::drawTitle(VkCommandBuffer cmd, const Window& window,
                                bool is_focused) noexcept {
    if (!text_pipeline_ || !glyphs_ || window.title_.empty()) return;
    constexpr float kSize = 12.0f;      // as Windows 11's
    constexpr float kInset = 12.0f;     // from the window's left, and clear of the buttons
    constexpr float kBaseline = 18.0f;  // from the bar's top: the capitals in its middle
    constexpr float scale = kSize / xrender::GlyphCache::kRefSize;
    const auto width = [](const std::vector<xrender::ShapedGlyph>& line) {
        float w = 0.0f;
        for (const auto& g : line) w += g.x_advance_ * scale;
        return w;
    };

    const float room = buttonX(TitleButton::Minimize, window.size_.width_) - 2.0f * kInset;
    auto line = shapeLine(window.title_);
    if (width(line) > room) {
        const auto dots = shapeLine("\u2026");
        const float dots_w = width(dots);
        if (dots_w > room) return;
        // (A whole cluster at a time: an accent goes with its letter.)
        while (!line.empty() && width(line) + dots_w > room) {
            const uint32_t last = line.back().cluster_;
            while (!line.empty() && line.back().cluster_ == last) line.pop_back();
        }
        line.insert(line.end(), dots.begin(), dots.end());
    }
    const float c = is_focused ? 0.95f : 0.50f;   // dimmed with the buttons
    drawLine(cmd, line, window.position_.x_ + kInset, window.position_.y_ - kTitleBarHeight + kBaseline, kSize,
             c, c, c, 1.0f);
}

} // namespace fbx::xserver
