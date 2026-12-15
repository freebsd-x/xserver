#pragma once

// Screen capture for developers: the fbx-screenshot command saves a PNG of the
// screen as it is, for someone (or a coding agent) working in a terminal to look
// at. As USB debugging on a phone, it's off until the user turns it on (Settings >
// Developer access), and then each capture is announced. Apps never get it: only
// the built-in command, outside any sandbox. Nothing secret is captured: not
// while the screen is locked or at the login greeter.

#include <string_view>

namespace fbx::xserver::devcapture {

// The setting (ConfigService), "1" when on.
inline constexpr const char* kConfigKey = "developer.screen_capture";

enum class Answer { Capture, Off, Sandboxed, Secure };

[[nodiscard]] constexpr Answer decide(bool turned_on, bool sandboxed, bool secure_screen) noexcept {
    if (sandboxed) return Answer::Sandboxed;
    if (!turned_on) return Answer::Off;
    if (secure_screen) return Answer::Secure;
    return Answer::Capture;
}

// What the command prints when it's refused.
[[nodiscard]] constexpr std::string_view why(Answer a) noexcept {
    switch (a) {
        case Answer::Off:       return "screen capture is off: turn on Settings > Developer access";
        case Answer::Sandboxed: return "not from a sandboxed process";
        case Answer::Secure:    return "the screen is locked (or at the login screen): nothing is captured";
        case Answer::Capture:   return "";
    }
    return "";
}

}  // namespace fbx::xserver::devcapture
