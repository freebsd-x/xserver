#pragma once
#include <functional>
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
namespace fbx::xserver {
// com.freebsdx.A11ySettings — persisted quick accessibility prefs (font-size
// preset, cursor scale, high-contrast, magnifier) with per-field setters. Applying
// these visually needs toolkit/compositor hooks; this persists + broadcasts so the
// UI reflects them. (Wire name is "A11ySettings", not "AccessibilitySettings",
// because the latter overflows the 32-byte service_name_ field.)
class A11ySettingsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    // com.freebsdx.A11yPanel — the full accessibility panel (AccessibilityPanelOpcode,
    // AccessibilitySettings), on the same config keys.
    static void handlePanelMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept;
    // Is the screen reader on (announcements spoken — speech.h)?
    static bool screenReaderOn() noexcept;
    // What applies the settings (main: the renderer's high contrast and
    // magnifier, the cursor, the key filters…): called now and on every change.
    static void init(std::function<void(const shared::AccessibilitySettings&)> apply) noexcept;
    // A setting kept elsewhere changed (reduce motion): apply and tell the panels.
    static void changed() noexcept;
    // What apps follow (text size, reduce motion): com.freebsdx.Accessibility's
    // Preferences, asked for and broadcast on every change.
    [[nodiscard]] static shared::AccessibilityPreferences preferences() noexcept;
    // The text size, 0–3 (also com.freebsdx.TextSize's Small/Normal/Large).
    [[nodiscard]] static uint32_t textSize() noexcept;
    static void setTextSize(uint32_t size) noexcept;
    // The accessibility cursor size (1–4) as a factor on the cursor: 1×–2×,
    // as far as the 64×64 hardware cursor goes.
    [[nodiscard]] static float cursorFactor(uint32_t size) noexcept;
};
}  // namespace fbx::xserver
