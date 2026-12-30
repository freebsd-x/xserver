#pragma once
#include "xserver/key_filters.h"
#include "xserver/super_tap.h"
#include "xserver/whole_steps.h"

#include "xserver/input_devices.h"
#include "xserver/seat_manager.h"
#include "shared/protocol.h"
#include <libinput.h>
#include <xkbcommon/xkbcommon.h>
#include <libudev.h>
#include <functional>
#include <utility>
#include <map>
#include <string>
#include <vector>
#include <unordered_map>
#include <expected>
#include <system_error>
#include <memory>

namespace fbx::xserver {

struct UdevDeleter { void operator()(udev* u) const noexcept; };
struct LibinputDeleter { void operator()(libinput* li) const noexcept; };

using UniqueUdev = std::unique_ptr<udev, UdevDeleter>;
using UniqueLibinput = std::unique_ptr<libinput, LibinputDeleter>;

class InputManager {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<InputManager>, std::error_code> create(ISeatManager* seatManager) noexcept;
    
    ~InputManager() noexcept = default;
    
    InputManager(const InputManager&) = delete;
    InputManager& operator=(const InputManager&) = delete;
    InputManager(InputManager&&) noexcept = default;
    InputManager& operator=(InputManager&&) noexcept = default;

    [[nodiscard]] int getFd() const noexcept;

    // A key's character on the US layout (0 for none): what a physical key gives
    // without a keymap, for the on-screen keyboard's keys.
    [[nodiscard]] static int32_t charForKey(uint32_t key, bool shift) noexcept;

    // VT switch: close every input device (suspend) when the seat goes away,
    // reopen them (resume) when it comes back. The seat daemon revokes input
    // fds while we're switched away, so the old ones can't be kept.
    void suspend() noexcept;
    void resume() noexcept;
    [[nodiscard]] std::expected<std::vector<shared::InputMessage>, std::error_code> dispatch() noexcept;

    // The accessibility key filters (sticky, slow, bounce keys): applied to
    // every key from here on.
    void setKeyFilters(const KeyFilters::Config& c) noexcept { key_filters_.configure(c); }
    // Slow keys held long enough by now: their KeyPress messages.
    [[nodiscard]] std::vector<shared::InputMessage> dueKeys() noexcept;

    // Must be called once after the DRM output resolution is known so that
    // touch/stylus absolute coordinates can be scaled to screen pixels.
    void setScreenSize(uint32_t w, uint32_t h) noexcept { screen_w_ = w; screen_h_ = h; }
    // Where the pointer is now. Needed for devices that say where to put it (a virtual
    // machine's mouse) rather than how far to move it: MouseMove messages are deltas.
    void setPointerQuery(std::function<std::pair<float, float>()> q) { pointer_query_ = std::move(q); }

    // Natural (reverse) scroll direction, applied to every device that supports
    // it — new devices at add time and existing ones immediately. Driven by
    // com.freebsdx.ScrollDir.
    void setNaturalScroll(bool enabled) noexcept;

    // Enable/disable touchpad devices (send-events mode), applied to every
    // touchpad — new devices at add time and existing ones immediately. Driven by
    // com.freebsdx.Touchpad.
    void setTouchpadEnabled(bool enabled) noexcept;
    [[nodiscard]] bool hasTouchpad() const noexcept;

    // Pointer preferences (com.freebsdx.Pointer): speed 1-10, adaptive vs flat
    // acceleration, tap-to-click. Applied live + re-applied to hot-plugged devices.
    // (Natural scroll is handled by setNaturalScroll / com.freebsdx.ScrollDir.)
    void setPointerConfig(uint32_t speed, bool acceleration, bool tap_to_click) noexcept;

    // Live devices for com.freebsdx.InputDevice.
    [[nodiscard]] std::vector<inputdev::DeviceInfo> listDevices() const noexcept;

    // Per-device speed (com.freebsdx.InputDevice): wins over the global pointer
    // speed for that device, now and when it's re-plugged.
    void setDeviceOverride(uint32_t id, uint32_t sensitivity, bool adaptive) noexcept;

    // Keyboard layout (com.freebsdx.Keymap): characters come from this XKB
    // layout instead of the built-in US table. False (old layout kept) if
    // xkbcommon can't build it.
    bool setKeymap(const std::string& layout, const std::string& variant) noexcept;

    // Called after a device is added or removed.
    void setOnDevicesChanged(std::function<void()> cb) noexcept { on_devices_changed_ = std::move(cb); }
    // The laptop's lid: true closed, false opened.
    void setOnLid(std::function<void(bool)> cb) noexcept { on_lid_ = std::move(cb); }

    static int openRestricted(const char* path, int flags, void* userData) noexcept;
    static void closeRestricted(int fd, void* userData) noexcept;

private:
    explicit InputManager(ISeatManager* seatManager) noexcept;
    std::expected<void, std::error_code> init() noexcept;

    // Apply per-device config (tap-to-click + natural scroll) on device add.
    void applyDeviceConfig(libinput_device* dev) noexcept;

    ISeatManager* seat_manager_{nullptr};

    // Devices are ref'd on add / unref'd on remove so natural-scroll changes can
    // be re-applied live.
    std::vector<libinput_device*> devices_;
    bool     natural_scroll_{false};
    bool     touchpad_enabled_{true};
    uint32_t pointer_speed_{5};        // 1-10
    bool     pointer_accel_{true};     // adaptive (vs flat)
    bool     pointer_tap_{true};       // tap-to-click on touchpads
    std::map<uint32_t, inputdev::Override> device_overrides_;  // by device id
    std::function<void()> on_devices_changed_;
    std::function<void(bool)> on_lid_;
    // A touchpad is identified by tap capability (matches applyDeviceConfig).
    static bool isTouchpad(libinput_device* dev) noexcept;
    // Apply the current pointer prefs to one device (accel speed/profile + tap).
    void applyPointerTo(libinput_device* dev) noexcept;
    UniqueUdev udev_{nullptr};

    uint32_t modifiers_{0};
    ModifierKeys modifier_keys_;
    KeyFilters key_filters_;
    WholeSteps pointer_x_, pointer_y_, wheel_x_, wheel_y_;
    SuperTap super_tap_;
    void handleKey(uint32_t key, bool pressed, std::vector<shared::InputMessage>& messages) noexcept;

    // XKB keymap + state for character translation (null → US table).
    std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> xkb_ctx_{nullptr, &xkb_context_unref};
    std::unique_ptr<xkb_keymap,  decltype(&xkb_keymap_unref)>  xkb_keymap_{nullptr, &xkb_keymap_unref};
    std::unique_ptr<xkb_state,   decltype(&xkb_state_unref)>   xkb_state_{nullptr, &xkb_state_unref};

    uint32_t lamps_{0};               // Num, Caps and Scroll Lock's, as last lit (key_lamps.h)
    void lightLamps() noexcept;

    // Screen dimensions used to transform touch/stylus absolute coordinates.
    std::function<std::pair<float, float>()> pointer_query_;
    uint32_t screen_w_{1920};
    uint32_t screen_h_{1080};

    // Slot-0 tracking for backward-compat mouse-relative-delta synthesis.
    float touch0_prev_x_{-1.0f};
    float touch0_prev_y_{-1.0f};

    // Map to track the seat's device_id and retain UniqueFd ownership.
    std::unordered_map<int, SeatDevice> open_devices_;

    // MUST be the last-declared member so it is destroyed FIRST: libinput_unref()
    // calls back into closeRestricted(), which touches open_devices_ and
    // seat_manager_. If those were torn down before libinput, the callback would
    // dereference a freed hash table and crash — the segfault that previously
    // aborted shutdown before the CRTC could be restored.
    UniqueLibinput libinput_{nullptr};
};

} // namespace fbx::xserver
