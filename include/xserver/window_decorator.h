#pragma once

#include <vulkan/vulkan.h>
#include <memory>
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

constexpr float kCornerRadius   = 10.0f;  // rounded window top corners (a maximized one's are square)
constexpr float kShadowReach    = 30.0f;  // how far the shadow goes, at most (see decorate())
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
    [[nodiscard]] std::expected<void, DecorationError> decorate(
        VkCommandBuffer cmd,
        const Window& window,
        VkDescriptorSet windowDescriptor,
        bool is_focused = true,
        TitleButton hovered = TitleButton::None) noexcept;

    void setTitleTextResources(VkPipeline pipeline, VkPipelineLayout layout,
                                VkDescriptorSet desc_set,
                                const xrender::FontAtlas* atlas,
                                xrender::TextShaper* shaper) noexcept;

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

    // Draws the title bar's buttons, for a frame whose bar is w wide at (x, by).
    void drawButtons(VkCommandBuffer cmd, float x, float by, float w,
                     bool maximized, bool is_focused, TitleButton hovered) noexcept;

    // Renders the window title, centred in the title bar and cut off before the buttons.
    // is_focused controls text colour (bright vs. dimmed).
    void drawTitle(VkCommandBuffer cmd, const Window& window, bool is_focused) noexcept;

    [[maybe_unused]] VkDevice         device_;
    [[maybe_unused]] VkRenderPass     render_pass_;
    VkPipeline       solid_pipeline_;
    VkPipelineLayout solid_layout_;
    float            screen_w_{0.0f};
    float            screen_h_{0.0f};

    VkPipeline rounded_pipeline_{VK_NULL_HANDLE};

    VkPipeline            title_pipeline_{VK_NULL_HANDLE};
    VkPipelineLayout      title_layout_{VK_NULL_HANDLE};
    VkDescriptorSet       title_desc_set_{VK_NULL_HANDLE};
    const xrender::FontAtlas*  title_atlas_{nullptr};
    xrender::TextShaper*       title_shaper_{nullptr};
};

} // namespace fbx::xserver
