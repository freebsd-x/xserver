#pragma once

#include <cstdint>
#include <libinput.h>
#include <xkbcommon/xkbcommon.h>

// The lamps of Num Lock, Caps Lock and Scroll Lock, as the keyboard's state has them. The
// system leaves them alone while the desktop has the keyboard (K_CODE): they're ours to light.
namespace fbx::xserver {

inline uint32_t keyLamps(xkb_state* state) noexcept {
    if (!state) return 0;
    uint32_t on = 0;
    const auto lamp = [&](const char* name, uint32_t bit) { if (xkb_state_led_name_is_active(state, name) > 0) on |= bit; };
    lamp(XKB_LED_NAME_NUM, LIBINPUT_LED_NUM_LOCK);
    lamp(XKB_LED_NAME_CAPS, LIBINPUT_LED_CAPS_LOCK);
    lamp(XKB_LED_NAME_SCROLL, LIBINPUT_LED_SCROLL_LOCK);
    return on;
}

}  // namespace fbx::xserver
