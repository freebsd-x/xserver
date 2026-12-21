#pragma once

// What the text console had on each display before the first compositor took
// over: its framebuffer and mode, enough to put it back. When one compositor
// hands the screen to the next (the sign-in screen to a desktop, and back;
// HoldScreen in xsessiond_protocol.h) the console never comes up in between, so
// the next one can't read this for itself: xsessiond passes it on, as text, in
// kConsoleScreenEnv.
//
//   CRTC.CONNECTOR.FB.X.Y.MODE;...   numbers in decimal, MODE the kernel's
//                                    drm_mode_modeinfo in hex (empty: it was off)

#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

inline constexpr const char* kConsoleScreenEnv = "FBX_CONSOLE_SCREEN";

struct ConsoleScreen {
    static constexpr size_t kModeBytes = 68;          // sizeof(drm_mode_modeinfo)
    uint32_t crtc = 0, connector = 0, fb = 0, x = 0, y = 0;
    bool on = false;
    std::array<uint8_t, kModeBytes> mode{};
    bool operator==(const ConsoleScreen&) const = default;
};

inline std::string formatConsoleScreens(const std::vector<ConsoleScreen>& all) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (const auto& s : all) {
        for (uint32_t n : {s.crtc, s.connector, s.fb, s.x, s.y}) out += std::to_string(n) + ".";
        if (s.on)
            for (uint8_t b : s.mode) { out += hex[b >> 4]; out += hex[b & 15]; }
        out += ';';
    }
    return out;
}

// nullopt if any of it is wrong.
inline std::optional<std::vector<ConsoleScreen>> parseConsoleScreens(std::string_view t) {
    std::vector<ConsoleScreen> all;
    while (!t.empty()) {
        const size_t end = t.find(';');
        if (end == std::string_view::npos || all.size() >= 16) return std::nullopt;
        std::string_view one = t.substr(0, end);
        t.remove_prefix(end + 1);
        ConsoleScreen s;
        for (uint32_t* n : {&s.crtc, &s.connector, &s.fb, &s.x, &s.y}) {
            const size_t dot = one.find('.');
            if (dot == std::string_view::npos || dot == 0) return std::nullopt;
            const auto [p, ec] = std::from_chars(one.data(), one.data() + dot, *n);
            if (ec != std::errc{} || p != one.data() + dot) return std::nullopt;
            one.remove_prefix(dot + 1);
        }
        if (s.crtc == 0) return std::nullopt;
        if (!one.empty()) {
            if (one.size() != 2 * ConsoleScreen::kModeBytes) return std::nullopt;
            for (size_t i = 0; i < s.mode.size(); ++i) {
                const char* at = one.data() + 2 * i;
                const auto [p, ec] = std::from_chars(at, at + 2, s.mode[i], 16);
                if (ec != std::errc{} || p != at + 2) return std::nullopt;
            }
            s.on = true;
        }
        all.push_back(s);
    }
    return all;
}

} // namespace fbx::xserver
