#pragma once
// What a visitor over Remote Desktop types and points at, as this computer's own keyboard and
// mouse would give it: with the modifiers it holds down, and the desktop's shortcuts told apart.
// Pure: RFB's keys and buttons come in, input comes out. One for each visitor.

#include "shared/protocol.h"
#include "xserver/shortcuts.h"
#include "xserver/super_tap.h"

#include <cstdint>
#include <set>
#include <vector>

namespace fbx::xserver {

class RemoteInput {
public:
    using Clock = SuperTap::Clock;
    struct Event {
        shared::InputMessage m{};
        bool                 at = false;   // a MouseMove to a place on the screen, not by so much
    };
    // A key of the US keyboard, whether Shift is needed for it there, and the character it
    // types. code 0: none we know.
    struct Key {
        uint32_t code = 0;
        bool     shift = false;
        int32_t  ch = 0;
    };

    static Key keyOf(uint32_t sym) noexcept {
        if (sym >= 0x20 && sym <= 0x7E) {
            // What each key types, without Shift and with it, by its code (0: not one that types).
            static constexpr char kPlain[]   = "\0\0" "1234567890-=\0\0qwertyuiop[]\0\0asdfghjkl;'`\0\\zxcvbnm,./";
            static constexpr char kShifted[] = "\0\0" "!@#$%^&*()_+\0\0QWERTYUIOP{}\0\0ASDFGHJKL:\"~\0|ZXCVBNM<>?";
            static_assert(sizeof(kPlain) == 55 && sizeof(kShifted) == 55);
            const auto ch = static_cast<int32_t>(sym);
            if (sym == ' ') return {57, false, ch};
            for (uint32_t k = 2; k < 54; ++k) {
                if (kPlain[k] == static_cast<char>(sym)) return {k, false, ch};
                if (kShifted[k] == static_cast<char>(sym)) return {k, true, ch};
            }
            return {};
        }
        if (sym >= 0xFFBE && sym <= 0xFFC7) return {59 + sym - 0xFFBE};       // F1 to F10
        if (sym >= 0xFFB0 && sym <= 0xFFB9) return keyOf('0' + sym - 0xFFB0);  // the number pad's digits
        switch (sym) {
        case 0xFF08: return {14};                          // BackSpace
        case 0xFF09: case 0xFE20: case 0xFF89: return {15, false, '\t'};   // Tab, Shift+Tab, the pad's
        case 0xFF0D: case 0xFF8D: return {28, false, '\n'};                // Return, the pad's Enter
        case 0xFF1B: return {1};                           // Escape
        case 0xFF51: case 0xFF96: return {105};            // Left (and the pad's, as those below)
        case 0xFF52: case 0xFF97: return {103};            // Up
        case 0xFF53: case 0xFF98: return {106};            // Right
        case 0xFF54: case 0xFF99: return {108};            // Down
        case 0xFF50: case 0xFF95: return {102};            // Home
        case 0xFF57: case 0xFF9C: return {107};            // End
        case 0xFF55: case 0xFF9A: return {104};            // Page Up
        case 0xFF56: case 0xFF9B: return {109};            // Page Down
        case 0xFF63: case 0xFF9E: return {110};            // Insert
        case 0xFFFF: case 0xFF9F: return {111};            // Delete
        case 0xFFAA: return keyOf('*');                    // the pad's own signs
        case 0xFFAB: return keyOf('+');
        case 0xFFAD: return keyOf('-');
        case 0xFFAE: return keyOf('.');
        case 0xFFAF: return keyOf('/');
        case 0xFF13: return {119};                         // Pause
        case 0xFF61: return {99};                          // Print Screen
        case 0xFF67: return {127};                         // Menu
        case 0xFF31: return {122};                         // 한/영
        case 0xFF34: return {123};                         // 한자
        case 0xFFC8: return {87};                          // F11
        case 0xFFC9: return {88};                          // F12
        case 0xFFE1: return {42};                          // Shift, left and right
        case 0xFFE2: return {54};
        case 0xFFE3: return {29};                          // Ctrl
        case 0xFFE4: return {97};
        case 0xFFE7: case 0xFFE9: return {56};             // Meta, Alt
        case 0xFFE8: case 0xFFEA: return {100};
        case 0xFFEB: return {125};                         // Super
        case 0xFFEC: return {126};
        default: return {};
        }
    }

    // A key of the visitor's, down or up.
    [[nodiscard]] std::vector<Event> key(uint32_t sym, bool pressed, Clock::time_point now) {
        const Key k = keyOf(sym);
        if (k.code == 0) return {};
        // Told of again while it's down: the visitor's own repeat. Ours repeats a held key.
        if (pressed ? !down_.insert(k.code).second : down_.erase(k.code) == 0) return {};
        return press(k, pressed, now);
    }

    // Where its pointer is, and the buttons down (RFB's bits: left, middle, right, then the
    // wheel up, down, left, right).
    [[nodiscard]] std::vector<Event> pointer(uint8_t buttons, uint16_t x, uint16_t y) {
        using T = shared::InputEventType;
        std::vector<Event> out;
        const uint8_t turned = buttons ^ buttons_;
        // (With a click too, if it hasn't moved: this computer's own mouse may have.)
        if (!seen_ || x != x_ || y != y_ || turned) out.push_back({{T::MouseMove, x, y, modifiers()}, true});
        seen_ = true;
        x_ = x;
        y_ = y;
        buttons_ = buttons;
        if (turned) tap_.cancel();
        const auto button = [&](uint8_t bit, int32_t code) {
            if (turned & bit) out.push_back({{T::MouseButton, code, (buttons & bit) ? 1 : 0, modifiers()}});
        };
        button(0x01, 272);
        button(0x02, 274);
        button(0x04, 273);
        const auto wheel = [&](uint8_t bit, int32_t across, int32_t down) {
            if (turned & buttons & bit) out.push_back({{T::MouseWheel, across, down, modifiers()}});
        };
        wheel(0x08, 0, -shared::kWheelNotch);
        wheel(0x10, 0, shared::kWheelNotch);
        wheel(0x20, -shared::kWheelNotch, 0);
        wheel(0x40, shared::kWheelNotch, 0);
        return out;
    }

    // It has left: what it still held down is let go.
    [[nodiscard]] std::vector<Event> gone() {
        std::vector<Event> out;
        if (buttons_) out = pointer(0, x_, y_);
        tap_.cancel();
        while (!down_.empty()) {
            const uint32_t code = *down_.begin();
            down_.erase(down_.begin());
            for (auto& e : press({code}, false, {})) out.push_back(e);
        }
        return out;
    }

    [[nodiscard]] uint32_t modifiers() const noexcept {
        const auto held = [&](uint32_t l, uint32_t r, uint32_t bit) { return down_.contains(l) || down_.contains(r) ? bit : 0u; };
        return held(42, 54, 1u) | held(29, 97, 2u) | held(56, 100, 4u) | held(125, 126, 8u);
    }

private:
    // As InputManager::handleKey does for this computer's own.
    std::vector<Event> press(const Key& k, bool pressed, Clock::time_point now) {
        using T = shared::InputEventType;
        std::vector<Event> out;
        const uint32_t mods = modifiers();
        if (tap_.key(k.code, pressed, mods & ~8u, now) && shortcuts::enabled(shortcuts::kLauncher)) out.push_back({{.type_ = T::LauncherToggle}});
        if (pressed && (k.code == 1 || k.code == 111) && (mods & 6u) == 6u) {        // Ctrl+Alt+Esc, Ctrl+Alt+Del
            out.push_back({{T::SecureMenu, k.code == 1 ? 1 : 0, 0, mods}});
            return out;
        }
        if (const auto what = pressed ? shortcuts::meaningOf(k.code, mods) : shortcuts::Meaning{}; what && what.type != T::KeyPress) {
            const bool shot = what.id == shortcuts::kScreenshot;
            out.push_back({{what.type, what.a, what.b, shot ? 0u : mods}});
            if (shot) return out;
        }
        if (!pressed && (k.code == 56 || k.code == 100)) out.push_back({{T::SwitcherDismiss, 0, 0, mods}});
        // (A visitor without a Shift key of its own, a phone, sends the capital alone. With Ctrl
        // it's Caps Lock that made it one, and Ctrl+Shift+C isn't Ctrl+C.)
        const uint32_t shift = pressed && k.shift && (mods & 14u) == 0 ? 1u : 0u;
        out.push_back({{T::KeyPress, static_cast<int32_t>(k.code), pressed ? 1 : 0, mods | shift, pressed ? k.ch : 0}});
        return out;
    }

    std::set<uint32_t> down_;            // the keys it holds down
    SuperTap           tap_;
    bool               seen_ = false;
    uint16_t           x_ = 0, y_ = 0;
    uint8_t            buttons_ = 0;
};

}  // namespace fbx::xserver
