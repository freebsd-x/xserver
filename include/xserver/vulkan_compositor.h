#pragma once

#include "xserver/frame_waiter.h"
#include <optional>
#include <atomic>
#include "xserver/scene_damage.h"
#include "xserver/surface_coverage.h"
#include "xserver/unique_fd.h"
#include "xserver/window_decorator.h"
#include "xserver/gpu_profiler.h"
#include "shared/protocol.h"
#include "xrender/font_atlas.h"
#include "xrender/text_shaper.h"
#include "xrender/font_manager.h"
#include <vulkan/vulkan.h>
#include <memory>
#include <vector>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <expected>
#include <string>
#include <system_error>
#include <chrono>

namespace fbx::xserver {

// ── iOS-style GPU cursor spring physics ─────────────────────────────────────
struct SpringScalar {
    float pos{0.f}, vel{0.f}, target{0.f};
    void setTarget(float t) noexcept { target = t; }
    void step(float dt) noexcept {
        constexpr float k = 400.f, d = 40.f;
        float force = -k * (pos - target) - d * vel;
        vel += force * dt;
        pos += vel * dt;
    }
    void snap() noexcept { pos = target; vel = 0.f; }
};

enum class CursorAnimState : uint8_t { Default, HoverButton, TextCaret, Drag };

struct GpuCursorState {
    float raw_x{960.f}, raw_y{540.f};
    SpringScalar sx, sy;      // position springs
    SpringScalar sw, sh;      // half-size springs
    SpringScalar sr;          // corner radius spring
    SpringScalar salpha;      // fill alpha spring
    CursorAnimState anim{CursorAnimState::Default};
    // Hover target for morphing
    float hover_cx{0}, hover_cy{0}, hover_hw{0}, hover_hh{0};
    bool  has_hover{false};
};

class WindowStack;

enum class VulkanError {
    InstanceCreationFailed,
    PhysicalDeviceNotFound,
    LogicalDeviceCreationFailed,
    ExtensionNotSupported,
    ImportFailed,
    MemoryAllocationFailed,
    DeviceLost
};

// Resources for one physical display output (double-buffered).
struct PerOutputTarget {
    std::vector<VkImage>        render_image{2, VK_NULL_HANDLE};
    std::vector<VkDeviceMemory> render_memory{2, VK_NULL_HANDLE};
    std::vector<VkImageView>    render_view{2, VK_NULL_HANDLE};
    std::vector<VkImage>        target_image{2, VK_NULL_HANDLE};
    std::vector<VkDeviceMemory> target_memory{2, VK_NULL_HANDLE};
    std::vector<VkImageView>    target_view{2, VK_NULL_HANDLE};
    std::vector<VkFramebuffer>  target_framebuffer{2, VK_NULL_HANDLE};
    std::array<void*, 2>        target_mapped{};   // frameData(): mapped on first use
    uint32_t stride{0};
    // Drawn straight into the target, in a layout the screen also takes (a DRM
    // format modifier: Intel's tiles, say); else drawn in render_image and copied
    // into a linear target (modifier 0).
    bool direct{false};
    uint64_t modifier{0};
    // Handed over to the display (another device: Mesa may keep its own picture
    // compressed until then), and to be taken back before the GPU uses it again.
    std::array<bool, 2> handed_over{};
    uint32_t width{1920};
    uint32_t height{1080};
    uint32_t current_frame{0};
    // Software rendering draws only what changed since the last frame.
    SceneTracker scene;
    DamageRegion damage;       // what changed for the last composite()
    // On the GPU the two buffers take turns: what changed while the other one was
    // drawn, to be drawn in this one too.
    std::array<DamageRegion, 2> missed;
    struct Backdrop {          // all that a frame shows besides windows
        VkImage wallpaper{VK_NULL_HANDLE};
        uint32_t fit{0};
        bool locked{false}, blank{false};
        float scale{0};
        bool high_contrast{false};
        float magnify{1.0f};
        bool operator==(const Backdrop&) const = default;
    } backdrop;
    bool overlay_shown{false};
};

class VulkanCompositor {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<VulkanCompositor>, VulkanError> create() noexcept;

    ~VulkanCompositor() noexcept;

    VulkanCompositor(const VulkanCompositor&) = delete;
    VulkanCompositor& operator=(const VulkanCompositor&) = delete;
    VulkanCompositor(VulkanCompositor&&) noexcept;
    VulkanCompositor& operator=(VulkanCompositor&&) noexcept;

    // Imports a DMA-BUF as a sampled VkImage
    [[nodiscard]] std::expected<VkImage, VulkanError> importExternalBuffer(int fd, uint32_t width, uint32_t height) noexcept;
    // Creates a 1×1 device-local VkImage filled with the given ARGB color (0xAARRGGBB)
    [[nodiscard]] std::expected<VkImage, VulkanError> createSolidColorImage(uint32_t argb) noexcept;
    // Uploads tightly packed RGBA8 as a device-local sampled texture + descriptor set.
    [[nodiscard]] std::expected<VkImage, VulkanError>
        createImageFromPixels(const uint8_t* rgba, uint32_t w, uint32_t h) noexcept;
    void releaseImage(VkImage image) noexcept;
    // Images a closed window still fading out shows (WindowStack::fading): releasing one
    // waits till it isn't held. Called each frame with those there are then.
    void hold(const std::vector<VkImage>& images) noexcept;

    // Desktop wallpaper: decode the image at `path` (PNG/SVG) and upload it as the
    // background texture drawn below every window. Empty path clears it (falls back
    // to the solid clear colour). fit_mode: 0=Cover, 1=Contain, 2=Stretch, 3=Center
    // (matches WallpaperSetRequest). Safe to call live (single-threaded loop).
    void setWallpaper(const std::string& path, uint32_t fit_mode = 0) noexcept;
    // Locked: nothing but the lock screen is drawn (nothing at all while it isn't there).
    void setLocked(bool locked) noexcept { locked_ = locked; }
    // Accessibility. High contrast: every window and the wallpaper drawn with
    // dark pushed to black and light to white (blit.frag). Magnifier: the first
    // output drawn `zoom` times larger around the pointer, which stays over the
    // same thing (so input needs no change); 1 is off.
    void setHighContrast(bool on) noexcept { high_contrast_ = on; }
    void setMagnifier(float zoom) noexcept { magnify_ = zoom < 1.0f ? 1.0f : zoom; }
    [[nodiscard]] bool magnifying() const noexcept { return magnify_ > 1.0f; }
    // Dark: nothing is drawn.
    void setBlank(bool blank) noexcept { blank_ = blank; }

    // Per-output: allocate render + scanout images for output_idx
    std::expected<void, VulkanError> createTarget(size_t output_idx, uint32_t width, uint32_t height,
                                                   bool hdr = false) noexcept;
    // Backward-compat: creates target for output 0
    std::expected<void, VulkanError> createTarget(uint32_t width, uint32_t height) noexcept;

    // Returns the DRM pixel format for the scanout image of the given output.
    // DRM_FORMAT_XRGB2101010 (10-bit) when HDR active, DRM_FORMAT_XRGB8888 (8-bit) otherwise.
    [[nodiscard]] uint32_t getDrmFormat(size_t output_idx = 0) const noexcept;

    // Per-output: composite window stack into output_idx's framebuffer
    [[nodiscard]] std::expected<void, VulkanError> composite(
        size_t output_idx,
        const WindowStack& window_stack,
        float cursor_x = 0.0f, float cursor_y = 0.0f,
        float damage_x = 0.0f, float damage_y = 0.0f,
        float damage_width = 1920.0f, float damage_height = 1080.0f
    ) noexcept;
    // Backward-compat: composites into output 0
    [[nodiscard]] std::expected<void, VulkanError> composite(
        const WindowStack& window_stack,
        float cursor_x = 0.0f, float cursor_y = 0.0f,
        float damage_x = 0.0f, float damage_y = 0.0f,
        float damage_width = 1920.0f, float damage_height = 1080.0f
    ) noexcept;

    // Frames that nobody waits for: composite() returns while the GPU still draws.
    // After one for each output, submitFrame(); then frameFd() is readable when they're
    // done, and takeFrame() says if they're to be shown (not if their buffers have been
    // replaced). Until then, frameBusy(), and no other may be drawn.
    bool deferFrames() noexcept;
    [[nodiscard]] bool framesDeferred() const noexcept { return frame_waiter_ != nullptr; }
    [[nodiscard]] std::expected<void, VulkanError> submitFrame() noexcept;
    [[nodiscard]] int frameFd() const noexcept { return frame_waiter_ ? frame_waiter_->fd() : -1; }
    [[nodiscard]] std::expected<bool, VulkanError> takeFrame() noexcept;
    [[nodiscard]] bool frameBusy() const noexcept { return frame_busy_; }

    // The layouts (DRM format modifiers) the screen of an output takes besides
    // linear, from its plane's IN_FORMATS: createTarget() then draws straight into
    // one the GPU can draw in, if there is one. Empty: linear, and a copy.
    void setScanoutModifiers(size_t output_idx, std::vector<uint64_t> modifiers) noexcept;
    // The layout of the output's frames (DRM format modifier; 0 is linear).
    [[nodiscard]] uint64_t getModifier(size_t output_idx = 0) const noexcept;

    // Per-output: export the last composited frame as a DMABUF fd
    [[nodiscard]] std::expected<int, VulkanError> exportTarget(size_t output_idx) noexcept;
    // Backward-compat: exports output 0
    [[nodiscard]] std::expected<int, VulkanError> exportTarget() noexcept;

    // Rendering on the CPU (no usable GPU): frames are ordinary memory, and can't be
    // handed to the display as a DMABUF.
    [[nodiscard]] bool isSoftware() const noexcept { return software_; }
    // The renderer's name, as Vulkan gives it ("AMD Radeon ...", "llvmpipe ...").
    [[nodiscard]] std::string deviceName() const noexcept;
    // The last composited frame, readable by the CPU until the next composite of the
    // output but one. Software rendering only.
    struct FrameData { const uint8_t* pixels; uint32_t stride; };
    [[nodiscard]] std::expected<FrameData, VulkanError> frameData(size_t output_idx) noexcept;

    // The parts of the output the last composite() drew; none if nothing had changed
    // (and then it's the same frame as before). Software rendering only.
    [[nodiscard]] const std::vector<PixelRect>& drawnRects(size_t output_idx) const noexcept;
    // The next frame is drawn whole.
    void damageAll() noexcept { for (auto& ot : output_targets_) ot.scene.reset(); }

    // Reads back pixels from the target image to CPU memory (Testing only)
    [[nodiscard]] std::expected<std::vector<uint32_t>, VulkanError> readbackPixels(uint32_t width, uint32_t height) noexcept;
    // A client's surface image as its app drew it (B8G8R8A8, w * 4 bytes a row): its own
    // pixels only, nothing over it. Waits for the GPU; on the thread that draws.
    [[nodiscard]] std::optional<std::vector<uint8_t>> readSurface(VkImage image, uint32_t w, uint32_t h) noexcept;
    // The bytes of output 0's last frame as the display reads them (Testing only;
    // GPU memory the CPU can map, else an error).
    [[nodiscard]] std::expected<std::vector<uint8_t>, VulkanError> rawTarget() noexcept;
    // Testing only: direct targets in memory the CPU can map, for rawTarget().
    void mappableTargets(bool yes) noexcept { mappable_targets_ = yes; }
    [[nodiscard]] std::expected<std::vector<uint8_t>, VulkanError> inspectSurfacePixels(VkImage surface_image, uint32_t width, uint32_t height) noexcept;

    uint32_t getFrameChecksum() noexcept;
    [[nodiscard]] uint32_t getStride(size_t output_idx = 0) const noexcept;
    [[nodiscard]] uint32_t getCurrentFrame(size_t output_idx = 0) const noexcept;
    [[nodiscard]] size_t outputCount() const noexcept { return output_targets_.size(); }
    [[nodiscard]] uint32_t outputWidth(size_t i) const noexcept { return i < output_targets_.size() ? output_targets_[i].width : 0; }
    [[nodiscard]] uint32_t outputHeight(size_t i) const noexcept { return i < output_targets_.size() ? output_targets_[i].height : 0; }

    // Debug overlay (Super+F3): renders a GPU-timing HUD on output 0.
    void toggleDebugOverlay() noexcept { debug_overlay_visible_ = !debug_overlay_visible_; }
    [[nodiscard]] bool isDebugOverlayVisible() const noexcept { return debug_overlay_visible_; }

    // Per-output GPU profiler access (read-only, for external status queries).
    [[nodiscard]] const GpuProfiler* getProfiler(size_t output_idx = 0) const noexcept {
        if (output_idx >= gpu_profilers_.size()) return nullptr;
        return gpu_profilers_[output_idx].get();
    }

    // Destroys and removes output targets beyond `count` (called on monitor unplug)
    void trimOutputs(size_t count) noexcept;

    // Informs the decorator which surface currently has keyboard focus so it
    // can colour the traffic-light buttons appropriately (active vs. inactive).
    void setFocusedSurface(uint32_t surface_id) noexcept { focused_surface_id_ = surface_id; }
    // The title button the pointer is on, and whose. True if that's news: draw again.
    bool setHoveredButton(uint32_t surface_id, TitleButton button) noexcept {
        if (button == TitleButton::None) surface_id = 0;
        if (surface_id == hovered_surface_id_ && button == hovered_button_) return false;
        hovered_surface_id_ = surface_id;
        hovered_button_ = button;
        return true;
    }

    [[nodiscard]] std::pair<uint32_t, TitleButton> hoveredButton() const noexcept { return {hovered_surface_id_, hovered_button_}; }

    // GPU cursor mode (iOS-style blob) — disabled by default.
    // Enable for touchpad/tablet mode; disable to use DRM hardware cursor.
    void setGpuCursorEnabled(bool enabled) noexcept;
    [[nodiscard]] bool isGpuCursorEnabled() const noexcept { return gpu_cursor_enabled_; }
    // The titles' fonts have just been read (once true): what's on the screen is to be drawn again.
    [[nodiscard]] bool titleFontsCame() noexcept {
        int read = kFontsRead;
        return title_fonts_->compare_exchange_strong(read, kFontsUsed);
    }

    // iOS-style GPU cursor — call these from the render/input loops.
    // These are no-ops when GPU cursor is disabled.
    void updateCursorPosition(float x, float y) noexcept;
    void setCursorHoverTarget(float cx, float cy, float hw, float hh) noexcept;
    void clearCursorHoverTarget() noexcept;

    // Capture the current rendered frame for `output_idx` into an anonymous shm fd.
    // Returns (shm_fd, ScreencopyFrameInfo) on success; the caller owns the fd.
    [[nodiscard]] std::expected<std::pair<int, shared::ScreencopyFrameInfo>, VulkanError>
        captureToShm(size_t output_idx = 0) noexcept;

    // A part of an output's last frame, copied by the GPU while it goes on: started, and
    // looked for later. One at a time for each of its users (GrabFor): recording, and
    // screenshots, where captureToShm's wait for everything drawn would be felt (the
    // desktop stood still for 0.2-0.4 s a screenshot). On the thread that draws.
    struct Part { uint32_t x, y, w, h; };
    struct Grabbed { const uint8_t* pixels; uint32_t w, h; };          // XRGB8888, w * 4 a row
    enum GrabFor : size_t { kForRecording = 0, kForScreenshot = 1, kGrabbers = 2 };
    bool startGrab(size_t output_idx, Part part, GrabFor by = kForRecording) noexcept;
    [[nodiscard]] bool grabbing(GrabFor by = kForRecording) const noexcept { return grabs_[by].busy; }
    // Once: the pixels are good until the next one is started.
    [[nodiscard]] std::optional<Grabbed> takeGrab(GrabFor by = kForRecording) noexcept;
    void endGrabs(GrabFor by = kForRecording) noexcept;

    [[nodiscard]] VkDevice getDevice() const noexcept { return device_; }
    [[nodiscard]] VkQueue getGraphicsQueue() const noexcept { return graphics_queue_; }

    bool needs_initial_clear_{true};

private:
    VulkanCompositor() noexcept = default;

    std::expected<void, VulkanError> init() noexcept;
    std::expected<void, VulkanError> setupPipeline() noexcept;
    std::expected<VkShaderModule, VulkanError> createShaderModule(const std::string& filename) const noexcept;
    uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const noexcept;
    void destroyOutputTarget(PerOutputTarget& ot) noexcept;
    // Which of an output's two buffers holds its last frame. (On the CPU there's only
    // ever one: it's copied to the screen, and the next frame is drawn over it.)
    [[nodiscard]] uint32_t lastBuffer(const PerOutputTarget& ot) const noexcept {
        return software_ || ot.current_frame == 0 ? 0 : (ot.current_frame - 1) % 2;
    }
    // What's to be drawn again, of the windows and everything else.
    void findDamage(PerOutputTarget& ot, size_t output_idx, const std::vector<Window>& windows,
                    float scale, float scene_offset, PixelRect outline) noexcept;
    // FBX_CHECK_DAMAGE: draw the frame whole too, and complain if it's another.
    void checkDamage(PerOutputTarget& ot, size_t output_idx, const WindowStack& ws) noexcept;
    bool checking_damage_{false};   // composite() is drawing that

    // The GPU is done with the deferred frame's images, which are about to go.
    void settleFrame() noexcept;
    void readFrameTime(size_t output_idx) noexcept;
    bool frame_busy_{false};        // deferred, and not taken yet
    bool frame_void_{false};        // and not to be shown
    std::vector<std::pair<size_t, VkCommandBuffer>> frame_cmds_;   // per output drawn
    VkFence frame_fence_{VK_NULL_HANDLE};
    std::atomic<bool> frame_lost_{false};

    VkInstance instance_{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
    std::string device_name_;
    bool software_{false};
    bool has_modifiers_{false};     // images in a DRM layout, passed on as dma-bufs
    uint32_t foreign_family_{VK_QUEUE_FAMILY_EXTERNAL};   // whom the display's images go to
    bool mappable_targets_{false};
    struct Grab {
        VkBuffer        buffer{VK_NULL_HANDLE};
        VkDeviceMemory  memory{VK_NULL_HANDLE};
        VkDeviceSize    size = 0;
        void*           mapped = nullptr;
        VkFence         fence{VK_NULL_HANDLE};
        VkCommandBuffer cmd{VK_NULL_HANDLE};
        uint32_t        w = 0, h = 0;
        bool            busy = false, coherent = true;
    } grabs_[kGrabbers];
    // Copies a part of the output's last frame into `to`; the image is left as it was.
    void copyOut(VkCommandBuffer cmd, PerOutputTarget& ot, Part part, VkBuffer to) noexcept;
    // A direct target's image to the display (away) or back to the GPU.
    void handOver(VkCommandBuffer cmd, PerOutputTarget& ot, uint32_t idx, bool away) noexcept;
    std::vector<std::vector<uint64_t>> scanout_modifiers_;   // per output
    // Two images straight from the GPU in one of `offered`; false if it can't.
    bool createDirectTarget(PerOutputTarget& ot, const std::vector<uint64_t>& offered) noexcept;
    VkDevice device_{VK_NULL_HANDLE};
    VkQueue graphics_queue_{VK_NULL_HANDLE};
    uint32_t graphics_queue_family_index_{0};

    VkRenderPass render_pass_{VK_NULL_HANDLE};
    VkRenderPass render_pass_load_{VK_NULL_HANDLE};
    VkDescriptorSetLayout descriptor_set_layout_{VK_NULL_HANDLE};
    VkPipelineLayout pipeline_layout_{VK_NULL_HANDLE};
    VkPipelineLayout pipeline_layout_flat_{VK_NULL_HANDLE};
    VkPipeline graphics_pipeline_{VK_NULL_HANDLE};
    VkPipeline exact_pipeline_{VK_NULL_HANDLE};   // graphics_pipeline_, pixel for pixel (software only)
    VkPipeline plain_pipeline_{VK_NULL_HANDLE};   // the same with no effects: only the pixels
    VkPipeline path_pipeline_{VK_NULL_HANDLE};
    VkPipeline solid_pipeline_{VK_NULL_HANDLE};
    VkPipeline rounded_pipeline_{VK_NULL_HANDLE};
    uint32_t    hovered_surface_id_{0};
    TitleButton hovered_button_{TitleButton::None};
    uint32_t   focused_surface_id_{999}; // surface with keyboard focus (999 = none)
    VkPipeline blur_h_pipeline_{VK_NULL_HANDLE};
    VkPipeline blur_v_pipeline_{VK_NULL_HANDLE};
    VkSampler sampler_{VK_NULL_HANDLE};
    VkSampler nearest_sampler_{VK_NULL_HANDLE};
    VkDescriptorPool descriptor_pool_{VK_NULL_HANDLE};
    struct SurfaceResource {
        VkDescriptorSet set_;
        VkImageView view_;
        VkDeviceMemory memory_;
        bool readable_{false};   // made to be copied from
    };
    std::vector<VkImage> held_, waiting_;   // (hold())
    std::unordered_map<VkImage, SurfaceResource> descriptor_sets_;
    // Where the shell's surfaces show anything (software only), by surface.
    std::unordered_map<uint32_t, SurfaceCoverage> coverage_;
    VkBuffer       coverage_buffer_{VK_NULL_HANDLE};   // their pixels, to look at
    VkDeviceMemory coverage_memory_{VK_NULL_HANDLE};
    void*          coverage_mapped_{nullptr};
    VkDeviceSize   coverage_size_{0};
    void lookAtShell(const WindowStack& ws) noexcept;
    // Whether all of a window's picture is solid (software only), by surface: it's copied
    // then, not drawn. Known only while its content stays as it is.
    static constexpr int64_t kWorthCopying = 128 * 1024;   // pixels: fewer are drawn
    struct Solid { VkImage image; bool yes; };
    std::unordered_map<uint32_t, Solid> solid_;
    void lookAtMoved(const std::vector<Window>& windows, const std::vector<PixelRect>& rects, float scale) noexcept;
    bool readSurface(VkImage image, const PixelRect& r) noexcept;   // into coverage_buffer_
    void freeCoverageBuffer() noexcept;

    // Per-output render + scanout targets
    std::vector<PerOutputTarget> output_targets_;

    // Per-output HDR mode flag (true = 10-bit HDR scanout image)
    std::vector<bool> output_hdr_mode_;

    // Offscreen Blur Resources (shared, output-independent)
    VkImage blur_temp_image_{VK_NULL_HANDLE};
    VkImageView blur_temp_view_{VK_NULL_HANDLE};
    VkDeviceMemory blur_temp_memory_{VK_NULL_HANDLE};
    VkFramebuffer blur_temp_framebuffer_{VK_NULL_HANDLE};
    VkDescriptorSet blur_temp_set_{VK_NULL_HANDLE};

    VkCommandPool command_pool_{VK_NULL_HANDLE};

    bool locked_ = false, blank_ = false;
    bool high_contrast_ = false;
    float magnify_ = 1.0f;
    float max_viewport_ = 4096.0f;   // the device's largest viewport: how far it can magnify
    // Desktop wallpaper background texture (drawn below all windows).
    VkImage       wallpaper_image_{VK_NULL_HANDLE};
    std::string   wallpaper_path_;   // currently-loaded path (dedup live reloads)
    uint32_t      wallpaper_fit_{0}; // 0=Cover 1=Contain 2=Stretch 3=Center
    uint32_t      wallpaper_img_w_{0}, wallpaper_img_h_{0}; // decoded native size (for aspect)

    std::unique_ptr<WindowDecorator> decorator_;

    // Title bar text rendering
    VkDescriptorSetLayout title_desc_set_layout_{VK_NULL_HANDLE};
    VkPipelineLayout      title_pipeline_layout_{VK_NULL_HANDLE};
    VkPipeline            title_pipeline_{VK_NULL_HANDLE};
    VkDescriptorPool      title_desc_pool_{VK_NULL_HANDLE};
    VkSampler             title_sampler_{VK_NULL_HANDLE};
    struct GlyphPage {   // a page of the glyph atlas, on the GPU
        VkImage         image{VK_NULL_HANDLE};
        VkDeviceMemory  memory{VK_NULL_HANDLE};
        VkImageView     view{VK_NULL_HANDLE};
        VkDescriptorSet set{VK_NULL_HANDLE};
    };
    static constexpr size_t kMaxGlyphPages = 4;   // 4 MB each; about 1500 characters
    std::vector<GlyphPage> glyph_pages_;
    std::unique_ptr<xrender::GlyphCache> glyphs_;
    std::unordered_set<std::string> titles_made_;   // their glyphs are in the atlas
    // The titles' fonts are read from the disk by a helper, from the start: read where frames
    // are drawn, with the first window, the desktop stood still for it (2 s on a hard disk
    // after a restart, seen 2027-01-01). Until they're there, titles aren't drawn.
    static constexpr int kFontsAwaited = 0, kFontsRead = 1, kFontsUsed = 2;
    std::shared_ptr<std::atomic<int>> title_fonts_ = std::make_shared<std::atomic<int>>(kFontsAwaited);

    // Makes and uploads the glyphs these windows' titles need and aren't there yet.
    // Not inside a render pass.
    void makeTitleGlyphs(const std::vector<Window>& windows) noexcept;
    [[nodiscard]] bool uploadGlyphPage(uint32_t page) noexcept;
    void initTitleTextPipeline() noexcept;
    void renderDebugOverlay(VkCommandBuffer cmd, size_t output_idx) noexcept;

    // ── Pipeline cache ────────────────────────────────────────────────────────
    // Loaded from ~/.freebsdx-vk-cache at init; validated against physical-device
    // header (vendor/device ID + UUID). Saved back on destruction.
    VkPipelineCache pipeline_cache_{VK_NULL_HANDLE};
    void loadPipelineCache() noexcept;   // called after device creation
    void savePipelineCache() noexcept;   // called from destructor

    // ── Descriptor-set reuse pool ─────────────────────────────────────────────
    // Free-list of VkDescriptorSet handles; surfaces return their set here on
    // release instead of leaking it back into the pool. Pre-warmed with 64 sets
    // at init so the first window batch pays zero vkAllocateDescriptorSets cost.
    std::vector<VkDescriptorSet> ds_free_list_;
    VkDescriptorSet allocateDescriptorSet() noexcept;
    VkDescriptorSet describeSurface(VkImageView view) noexcept;   // one, for drawing it
    void            freeDescriptorSet(VkDescriptorSet set) noexcept;

    // Per-output GPU timestamp profilers (indexed by output_idx)
    std::vector<std::unique_ptr<GpuProfiler>> gpu_profilers_;
    std::unique_ptr<FrameWaiter> frame_waiter_;   // waits for frame_fence_
    bool debug_overlay_visible_{false};

    // VK_EXT_debug_utils function pointers (null when extension unavailable)
    PFN_vkCmdBeginDebugUtilsLabelEXT pfn_begin_label_{nullptr};
    PFN_vkCmdEndDebugUtilsLabelEXT   pfn_end_label_{nullptr};

    // Vertex Buffer for Paths (Dynamic, shared across outputs)
    VkBuffer vertex_buffer_{VK_NULL_HANDLE};
    VkDeviceMemory vertex_memory_{VK_NULL_HANDLE};
    void* vertex_mapped_{nullptr};

    // ── GPU cursor pipeline (iOS-style blob, for touchpad/tablet mode) ─────────
    bool gpu_cursor_enabled_{false};
    VkPipeline cursor_pipeline_{VK_NULL_HANDLE};
    GpuCursorState cursor_state_{};
    std::chrono::steady_clock::time_point cursor_last_frame_{};

    uint32_t tessellatePath(const shared::PathData& path, float* vertex_ptr) noexcept;
};

} // namespace fbx::xserver
