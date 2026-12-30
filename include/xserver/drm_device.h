#pragma once
#include "xserver/refresh_rates.h"

#include "xserver/scene_damage.h"
#include "xserver/screens.h"
#include "xserver/unique_fd.h"
#include <map>
#include <optional>
#include <string>
#include <memory>
#include <vector>
#include <unordered_map>
#include <expected>
#include <array>
#include <mutex>
#include <atomic>
#include <system_error>
#include <functional>
#include <xf86drm.h>
#include <xf86drmMode.h>

namespace fbx::xserver {

class ISeatManager;

struct DrmProperty {
    uint32_t id_;
    uint64_t value_;
};

struct DrmObject {
    uint32_t id_;
    uint32_t type_;
    std::unordered_map<std::string, DrmProperty> props_;
};

struct ConnectorInfo {
    uint32_t width_;
    uint32_t height_;
    uint32_t refresh_rate_;
    bool connected_;
};

// DRM dumb buffer used as a hardware cursor image.
struct CursorPlane {
    uint32_t gem_handle{0};
    uint32_t pitch{0};
    void*    mapped{nullptr};
    int32_t  hot_x{1};
    int32_t  hot_y{1};
};

// Logical display output: one connector → one CRTC → one primary plane.
struct Output {
    uint32_t connector_id{0};
    uint32_t crtc_id{0};
    uint32_t plane_id{0};
    uint32_t crtc_index{0};   // index into crtcs_ vector (for property lookup)
    uint32_t plane_index{0};  // index into planes_ vector (for property lookup)
    ConnectorInfo mode{};
    bool active{false};
    bool     vrr_enabled{false};        // current VRR state (mirrors kernel CRTC VRR_ENABLED)
    bool     hdr_enabled{false};        // current HDR state
    uint32_t hdr_metadata_blob_id{0};   // DRM blob ID (non-zero when HDR active)
};

// Called after each DRM page flip completes with the kernel-provided timestamps.
using DrmFlipCallback = std::function<void(uint32_t crtc_id, uint32_t sequence,
                                           uint32_t tv_sec, uint32_t tv_usec)>;

class DrmDevice {
public:
    static std::expected<std::unique_ptr<DrmDevice>, std::error_code> create(ISeatManager& seat_manager) noexcept;

    explicit DrmDevice(UniqueFd fd, ISeatManager* seat_manager, int device_id) noexcept;
    ~DrmDevice() noexcept;

    DrmDevice(const DrmDevice&) = delete;
    DrmDevice& operator=(const DrmDevice&) = delete;
    DrmDevice(DrmDevice&&) = delete;
    DrmDevice& operator=(DrmDevice&&) = delete;

    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    std::expected<void, std::error_code> discoverResources() noexcept;
    std::expected<void, std::error_code> rescan() noexcept;
    // Whether a monitor is plugged in, as of the last scan: not the laptop's own screen.
    [[nodiscard]] bool hasMonitor() const noexcept { return monitor_; }
    // The laptop's own screen left dark (its lid shut) while there's a monitor: from the
    // next rescan() on. Without a monitor it's used all the same.
    void usePanel(bool use) noexcept { use_panel_ = use; }
    [[nodiscard]] bool usesPanel() const noexcept { return use_panel_; }
    // How the two are used, from the next rescan() on. There's always one lit.
    void use(const screens::Use& how) noexcept { use_panel_ = how.laptop; use_ = how; }
    // The monitor that's plugged in, used or not, as of the last scan.
    struct Monitor { uint32_t connector{0}; uint64_t key{0}; std::string name; uint32_t width{0}, height{0}; bool has_panels_size{false}; };
    [[nodiscard]] const Monitor& monitor() const noexcept { return the_monitor_; }
    [[nodiscard]] std::pair<uint32_t, uint32_t> panelSize() const noexcept { return panel_size_; }
    [[nodiscard]] bool isMonitor(size_t output_idx) const noexcept { return output_idx < outputs_.size() && outputs_[output_idx].connector_id == the_monitor_.connector; }
    // The sizes and rates the monitor offers, largest first (refresh::sizes), and the one
    // chosen for a monitor (by its key), if any, used whenever it's lit from now on.
    [[nodiscard]] std::vector<refresh::Mode> monitorModes() const noexcept;
    [[nodiscard]] refresh::Mode monitorPreferred() const noexcept;     // (all 0: none)
    void setModeChooser(std::function<std::optional<refresh::Mode>(uint64_t monitor_key)> f) noexcept { chooser_ = std::move(f); }

    ConnectorInfo getNativeResolution(uint32_t connector_id) noexcept;
    [[nodiscard]] int startMode(const drmModeConnector& conn) const noexcept;   // its index in conn.modes
    std::map<uint32_t, uint32_t> chosen_hz_;             // connector → the rate chosen for it
    std::function<std::optional<refresh::Mode>(uint64_t)> chooser_;
    [[nodiscard]] int chosenMode(const drmModeConnector& conn) const noexcept;   // -1: none

    [[nodiscard]] drmModeAtomicReqPtr allocateAtomicReq() const noexcept;
    [[nodiscard]] bool commitAtomic(drmModeAtomicReqPtr req, uint32_t flags, void* user_data) noexcept;
    
    void fetchObjectProperties(DrmObject& obj) noexcept;
    [[nodiscard]] uint32_t getPropertyId(const DrmObject& obj, const std::string& prop_name) const noexcept;

    [[nodiscard]] std::expected<uint32_t, std::error_code> createDumbBuffer(uint32_t width, uint32_t height, uint32_t bpp, uint32_t& pitch, uint64_t& size, uint32_t& handle) noexcept;
    [[nodiscard]] std::expected<uint32_t, std::error_code> addFramebuffer(uint32_t width, uint32_t height, uint32_t pixel_format, uint32_t handle, uint32_t pitch) noexcept;
    // modifier: the buffer's layout (DRM format modifier); 0, linear, says none.
    [[nodiscard]] std::expected<uint32_t, std::error_code> importFdAndAddFb(int client_fd, uint32_t width, uint32_t height, uint32_t pixel_format, uint32_t pitch, uint64_t modifier = 0) noexcept;
    // The layouts besides linear the output's plane shows `format` in (IN_FORMATS).
    [[nodiscard]] std::vector<uint64_t> scanoutModifiers(size_t output_idx, uint32_t format) const noexcept;
    // Could this output show it? Nothing changes on the screen.
    [[nodiscard]] bool canShow(size_t output_idx, uint32_t fb_id) noexcept;
    void handleEvent() noexcept;

    // Register a callback invoked from handleEvent() for every completed page flip.
    void setFlipCallback(DrmFlipCallback cb) noexcept { flip_callback_ = std::move(cb); }

    // Flip a Framebuffer to the primary plane of output 0 (backward-compat wrapper)
    [[nodiscard]] std::expected<void, std::error_code> flip(uint32_t fb_id, void* user_data = nullptr) noexcept;

    // Flip a Framebuffer to a specific output by index. `changed`: the only parts that
    // differ from what the output shows now.
    [[nodiscard]] std::expected<void, std::error_code> flipOutput(
        size_t output_idx, uint32_t fb_id, void* user_data = nullptr,
        const std::vector<PixelRect>* changed = nullptr) noexcept;

    // Copy scanout: for a display that can't show the renderer's buffers directly
    // (software rendering, or a driver without PRIME import such as xdrm_fb). The
    // finished frames are copied into dumb buffers, and those are flipped.
    [[nodiscard]] bool canImportBuffers() const noexcept;
    void setCopyScanout(bool on) noexcept { copy_scanout_ = on; }
    [[nodiscard]] bool copyScanout() const noexcept { return copy_scanout_; }
    // Copy a frame (XRGB8888, the output's size, `stride` bytes per line) and flip to it.
    // `changed`: the only parts that differ from the frame before.
    [[nodiscard]] std::expected<void, std::error_code> presentPixels(
        size_t output_idx, const uint8_t* pixels, uint32_t stride, void* user_data = nullptr,
        const std::vector<PixelRect>* changed = nullptr) noexcept;

    // Physically power on all connected outputs (DPMS ON)
    [[nodiscard]] std::expected<void, std::error_code> forceEnableDisplay() noexcept;

    // VRR (Variable Refresh Rate) — requires DRM atomic + CRTC VRR_ENABLED property.
    // isVrrCapable() returns true when the CRTC exposes the VRR_ENABLED property.
    // setVrrEnabled() issues a non-modeset atomic commit to toggle VRR.
    [[nodiscard]] bool isVrrCapable(size_t output_idx) const noexcept;
    // Which monitor it is: the same for one plugged in again, by its own description; its
    // socket's, if it gives none. Never 0.
    [[nodiscard]] uint64_t monitorKey(size_t output_idx) const noexcept;
    [[nodiscard]] std::expected<void, std::error_code> setVrrEnabled(size_t output_idx, bool enable) noexcept;

    // Refresh rate (com.freebsdx.RefreshRate). refreshRates: those this output offers
    // at its size, slowest first. setRefreshRate: a modeset to one of them, kept for
    // this connector when the outputs are enabled again; fails cleanly without such a mode.
    [[nodiscard]] std::vector<uint32_t> refreshRates(size_t output_idx) noexcept;
    [[nodiscard]] std::expected<void, std::error_code> setRefreshRate(size_t output_idx, uint32_t hz) noexcept;

    // Colour transform (com.freebsdx.ColorFilter): set the CRTC's 3x3 CTM from a
    // row-major matrix of non-negative coefficients. No-op (invalid_argument) when
    // the CRTC lacks the CTM property. Non-modeset atomic commit.
    std::expected<void, std::error_code> setColorMatrix(size_t output_idx,
                                                        const std::array<double, 9>& m) noexcept;

    // HDR output — requires DRM atomic + connector HDR_OUTPUT_METADATA property.
    // isHdrCapable() checks if the connector exposes the HDR_OUTPUT_METADATA property.
    // setHdrEnabled() creates/destroys a metadata blob and commits via atomic.
    [[nodiscard]] bool isHdrCapable(size_t output_idx) const noexcept;
    [[nodiscard]] std::expected<void, std::error_code> setHdrEnabled(
        size_t output_idx, bool enable, uint32_t max_luminance_nits = 1000) noexcept;

    // Hardware cursor plane (DRM_IOCTL_MODE_CURSOR2 / drmModeMoveCursor)
    // initCursor() allocates a 64×64 dumb buffer, draws an arrow at the given
    // display scale factor, and uploads it to every active CRTC.
    // Must be called after forceEnableDisplay().
    std::expected<void, std::error_code> initCursor(float scale = 1.0f) noexcept;
    // Redraw the cursor bitmap for the given wp_cursor_shape_device_v1 shape enum value
    // and re-upload it to all active CRTCs. Falls back to the arrow for unknown shapes.
    void setCursorShape(uint32_t shape, float scale = 1.0f) noexcept;
    // Move the cursor to (x, y) in CRTC-local coordinates for a given output.
    void moveCursor(size_t output_idx, int32_t x, int32_t y) noexcept;
    // Its picture, for a recording: premultiplied ARGB. Null if there's none, or it's hidden.
    struct CursorPicture { const uint32_t* pixels; uint32_t stride, size; int32_t hot_x, hot_y; };
    [[nodiscard]] std::optional<CursorPicture> cursorPicture() const noexcept;
    // Where the pointer was left (by the sign-in screen, or the desktop before this one): the
    // output it's on and its corner's place there, from the pointer plane the display still
    // has. Read before this one moves it.
    struct HandedPointer { size_t output; int32_t x, y; };
    static constexpr int32_t kArrowTip = 2;   // the arrow's hot spot, in from its corner (at 1x)
    [[nodiscard]] std::optional<HandedPointer> handedPointer() const noexcept;
    // Hide the cursor on a specific output (handle=0 disables the hardware plane).
    void hideCursor(size_t output_idx) noexcept;
    // Re-show a previously hidden cursor using the current cursor image.
    void showCursor(size_t output_idx) noexcept;
    // Hide / show the cursor on ALL active outputs at once.
    void hideCursorAll() noexcept;
    void showCursorAll() noexcept;

    // Power the connected displays down (DPMS off) or back up: the connectors' DPMS
    // property, which the kernel turns into the CRTC off/on keeping the planes as they
    // were, so what was last shown comes back with them. No flips while off (they'd
    // fail): the caller stops drawing first. True if every connector took it.
    bool setDpms(bool on) noexcept;   // (off: not a television's, which stays on, black)
    // setDpms(false), not waited for. A laptop's panel takes half a second and more to go
    // off, by its own rules, and the desktop stood still for it each time the screen went
    // dark. Turning one on again waits for one still going off, so that on comes last.
    void displaysOff() noexcept;
    [[nodiscard]] bool isTelevision(uint32_t connector_id) const noexcept;

    [[nodiscard]] const std::vector<DrmObject>& connectors() const noexcept { return connectors_; }
    [[nodiscard]] const std::vector<DrmObject>& crtcs() const noexcept { return crtcs_; }
    [[nodiscard]] const std::vector<DrmObject>& planes() const noexcept { return planes_; }
    [[nodiscard]] const std::vector<Output>& outputs() const noexcept { return outputs_; }

    // Restore each taken-over CRTC to the mode/framebuffer it had before the
    // compositor started (the text console / fbcon scanout). Called from the
    // destructor before drmDropMaster so the seat is handed back in a usable
    // state instead of a black/frozen last-frame. Idempotent.
    void restoreSavedCrtcs() noexcept;

    // For handing the screen to the next compositor (HoldScreen): what the
    // console had on each CRTC, and leaving our last frame up, with nothing
    // restored or freed (xsessiond keeps the device open; call before ending).
    [[nodiscard]] std::string consoleScreens() const;
    void leaveOnScreen() noexcept;

private:
    std::expected<void, std::error_code> enableAtomic() noexcept;
    void buildOutputAssignments(drmModeRes* res) noexcept;
    void clearColour() noexcept;     // every CRTC's CTM off

    // Original CRTC scanout state captured before the first modeset, so it can
    // be reinstated on shutdown. Owns the drmModeCrtc* (freed on restore).
    struct SavedCrtc {
        uint32_t     crtc_id{0};
        uint32_t     connector_id{0};
        drmModeCrtc* crtc{nullptr};
    };
    std::vector<SavedCrtc> saved_crtcs_;
    bool left_ = false;              // leaveOnScreen()
    // The compositor before us' last frame, by CRTC: shown until our first one.
    std::map<uint32_t, uint32_t> handed_;

    // Copy scanout's buffers, per output: one on screen, one to copy into.
    struct DumbFrame {
        uint32_t handle{0}, pitch{0}, fb_id{0};
        uint64_t size{0};
        uint8_t* pixels{nullptr};
        // What has changed since it was last copied into: all of it, at first.
        bool all_stale{true};
        DamageRegion stale;
    };
    struct CopyTarget {
        uint32_t  width{0}, height{0};
        uint32_t  next{0};            // the buffer to copy into
        DumbFrame frames[2];
    };
    bool copy_scanout_{false};
    std::vector<CopyTarget> copy_targets_;
    std::expected<void, std::error_code> createDumbFrame(uint32_t w, uint32_t h, DumbFrame& f) noexcept;
    void destroyDumbFrame(DumbFrame& f) noexcept;
    // The output's buffers, (re)made if it has none of its size.
    std::expected<CopyTarget*, std::error_code> copyTarget(size_t output_idx) noexcept;
    uint32_t dark_panel_{0};      // the connector of the laptop's screen that's left dark,
    DumbFrame dark_frame_;        // and the black picture it has meanwhile
    bool leaveDark(const Output& panel) noexcept;
    bool setConnectorDpms(uint32_t connector_id, bool on) noexcept;
    // Show the whole of fb_id on the output's primary plane.
    void addPlaneProps(drmModeAtomicReqPtr req, const Output& out, uint32_t fb_id) noexcept;

    static constexpr uint32_t kCursorSize = 64;

    // Per-output context passed as user_data through the DRM flip event pipeline.
    // Stored here (heap-stable via unique_ptr) so the pointer remains valid between
    // flipOutput() and the corresponding handleEvent() callback.
    struct FlipCtx {
        DrmDevice* self{nullptr};
        bool*      pending_flag{nullptr}; // cleared once it's shown (FlipWait)
    };
    std::vector<std::unique_ptr<FlipCtx>> flip_contexts_;
    DrmFlipCallback                        flip_callback_;

    UniqueFd fd_;
    struct GoingOff { std::mutex busy; std::atomic<bool> wanted{false}; };   // displaysOff()'s
    std::shared_ptr<GoingOff> going_off_ = std::make_shared<GoingOff>();
    ISeatManager* seat_manager_;
    int device_id_{-1};
    bool monitor_{false};
    bool use_panel_{true};
    screens::Use use_{};
    Monitor the_monitor_{};
    std::pair<uint32_t, uint32_t> panel_size_{0, 0};
    CursorPlane cursor_{};
    bool cursor_hidden_{false};   // hideCursorAll: another shape doesn't bring it back
    std::map<uint32_t, std::pair<int32_t, int32_t>> cursor_at_;   // where it points, by CRTC

    std::vector<DrmObject> connectors_;
    std::vector<DrmObject> crtcs_;
    std::vector<DrmObject> planes_;
    std::vector<Output> outputs_;
};

} // namespace fbx::xserver
