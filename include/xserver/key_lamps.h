#pragma once

#include <cstdint>
#include <initializer_list>
#include <libinput.h>
#include <utility>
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

// Caps Lock and Num Lock as they were, in another layout's state, which begins with none on.
// (Pressed there, as by hand: a layout may have made something else of the key.)
inline void carryLocks(xkb_state* from, xkb_state* to) noexcept {
    if (!from || !to) return;
    for (const auto& [name, key] : {std::pair{XKB_MOD_NAME_CAPS, 58 + 8}, std::pair{XKB_MOD_NAME_NUM, 69 + 8}})
        if (xkb_state_mod_name_is_active(from, name, XKB_STATE_MODS_LOCKED) > 0) {
            xkb_state_update_key(to, static_cast<xkb_keycode_t>(key), XKB_KEY_DOWN);
            xkb_state_update_key(to, static_cast<xkb_keycode_t>(key), XKB_KEY_UP);
        }
}

}  // namespace fbx::xserver
