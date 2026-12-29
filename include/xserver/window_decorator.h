#pragma once

#include <vulkan/vulkan.h>
#include <memory>
#include <string>
#include <vector>
#include "xserver/window_buttons.h"
#include "xserver/window_stack.h"
#include "xrender/font_atlas.h"
#include "xrender/text_shaper.h"
#include <expected>

namespace fbx::xserver {

enum class DecorationError {
    PipelineCreationFailed,
    BufferCreationFailed
};

// ── Geometry constants ────────────────────────────────────────────────────────
// All offsets are relative to window.position_ (top-left of the client area).

constexpr float kShadowReach    = 30.0f;  // how far the shadow goes, at most (see rounded.frag)
constexpr float kResizeHandle   =  6.0f;  // hit-zone width for resize edges

// ── WindowDecorator ───────────────────────────────────────────────────────────

class WindowDecorator {
public:
    explicit WindowDecorator(
        VkDevice device,
        VkRenderPass render_pass,
        VkPipeline solid_pipeline,
        VkPipelineLayout solid_layout) noexcept
        : device_(device), render_pass_(render_pass),
          solid_pipeline_(solid_pipeline), solid_layout_(solid_layout) {}

    // The size, in logical pixels, of the output drawn to. Set before decorating its
    // windows: the frame is placed by it, as the window's content is.
    void setScreenSize(float w, float h) noexcept { screen_w_ = w; screen_h_ = h; }

    // Renders the window frame (shadow, title bar, buttons at its right end, title).
    // is_focused: true when this window has keyboard focus (its frame is brighter).
    // hovered: the one of its buttons the pointer is on.
    // stretch: how its picture is, when its bar is in it (stretchOf): the buttons are too.
    [[nodiscard]] std::expected<void, DecorationError> decorate(
        VkCommandBuffer cmd,
        const Window& window,
        VkDescriptorSet windowDescriptor,
        bool is_focused = true,
        TitleButton hovered = TitleButton::None,
        Stretch stretch = {}) noexcept;

    // What text is drawn with: the pipeline (ui_text's shaders) and the glyphs, with a
    // descriptor set for each of the atlas's pages that's on the GPU.
    void setTextPipeline(VkPipeline pipeline, VkPipelineLayout layout) noexcept {
        text_pipeline_ = pipeline;
        text_layout_ = layout;
    }
    void setGlyphs(const xrender::GlyphCache* atlas, std::vector<VkDescriptorSet> pages) noexcept {
        glyphs_ = atlas;
        glyph_pages_ = std::move(pages);
    }

    // A line of text, shaped with the fallback fonts apps use.
    [[nodiscard]] static std::vector<xrender::ShapedGlyph> shapeLine(const std::string& text) noexcept;
    // Draws a shaped line from x, on its baseline. Glyphs that aren't in the atlas are left out.
    void drawLine(VkCommandBuffer cmd, const std::vector<xrender::ShapedGlyph>& line,
                  float x, float baseline, float size,
                  float r, float g, float b, float a) noexcept;

    // Registers the rounded-rect pipeline (uses the same pipeline_layout_flat_ 48-byte layout).
    void setRoundedPipeline(VkPipeline pipeline) noexcept { rounded_pipeline_ = pipeline; }

private:
    // Draws a solid axis-aligned rectangle.  Caller must have bound solid_pipeline_ first.
    void drawRect(VkCommandBuffer cmd,
                  float x, float y, float w, float h,
                  float r, float g, float b, float a) noexcept;

    // Draws a rounded rectangle with per-pixel SDF anti-aliasing, or with mark set a
    // title button's sign in the middle of it (see rounded.frag).
    // Binds rounded_pipeline_ internally.
    void drawRoundedRect(VkCommandBuffer cmd,
                         float x, float y, float w, float h, float radius,
                         float r, float g, float b, float a, float mark = 0.0f) noexcept;

    // Draws the shadow around a window at (x, y), its title bar included, whose top corners
    // are this round; a is how dark it is at the window's edge.
    void drawShadow(VkCommandBuffer cmd, float x, float y, float w, float h, float radius, float a) noexcept;

    // Draws the title bar's buttons, for a frame whose bar is w by bar_h at (x, by); on a
    // light bar their signs are dark.
    void drawButtons(VkCommandBuffer cmd, float x, float by, float w, float bar_h,
                     bool maximized, bool is_focused, bool light, TitleButton hovered,
                     Stretch stretch = {}) noexcept;

    // Renders the window title at the left of the title bar; one too long for it ends in "…".
    // is_focused controls text colour (bright vs. dimmed).
    void drawTitle(VkCommandBuffer cmd, const Window& window, bool is_focused) noexcept;

    [[maybe_unused]] VkDevice         device_;
    [[maybe_unused]] VkRenderPass     render_pass_;
    VkPipeline       solid_pipeline_;
    VkPipelineLayout solid_layout_;
    float            fade_{1.0f};      // the window's opacity, for all decorate() draws
    float            screen_w_{0.0f};
    float            screen_h_{0.0f};

    VkPipeline rounded_pipeline_{VK_NULL_HANDLE};

    VkPipeline       text_pipeline_{VK_NULL_HANDLE};
    VkPipelineLayout text_layout_{VK_NULL_HANDLE};
    const xrender::GlyphCache*   glyphs_{nullptr};
    std::vector<VkDescriptorSet> glyph_pages_;
};

} // namespace fbx::xserver
