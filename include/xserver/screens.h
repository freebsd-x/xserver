// SPDX-License-Identifier: MIT
// How the laptop's own screen and a monitor are used together, as chosen in Settings.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace fbx::xserver::screens {

enum class Show : uint8_t { Both = 0, Same = 1, Laptop = 2, Monitor = 3 };

struct Choice {
    Show show{Show::Both};
    bool monitor_main{false};   // the taskbar, the sign-in and new windows are on the monitor
    bool monitor_left{false};   // it stands to the left of the laptop's screen
    bool operator==(const Choice&) const = default;
};

// As it's saved: "both", "same", "laptop" or "monitor", then " main" and " left".
[[nodiscard]] inline std::string words(const Choice& c) {
    constexpr const char* kShow[] = {"both", "same", "laptop", "monitor"};
    return std::string(kShow[static_cast<size_t>(c.show) & 3]) + (c.monitor_main ? " main" : "") + (c.monitor_left ? " left" : "");
}
[[nodiscard]] inline Choice parse(std::string_view s) noexcept {
    const auto has = [&](std::string_view word) {
        for (size_t at = 0; at < s.size();) {
            const size_t end = std::min(s.find(' ', at), s.size());
            if (s.substr(at, end - at) == word) return true;
            at = end + 1;
        }
        return false;
    };
    return {has("same") ? Show::Same : has("laptop") ? Show::Laptop : has("monitor") ? Show::Monitor : Show::Both, has("main"), has("left")};
}

// Which screens are lit, and where they are.
struct Use {
    bool laptop{true}, monitor{true};
    bool monitor_first{false};  // it's output 0
    bool second_left{false};    // output 1 is to the left of output 0
    bool same{false};           // output 1 shows what output 0 does
    bool operator==(const Use&) const = default;
};
// `lid_shut`: the laptop's screen can't be seen. There's always one lit: with no monitor the
// laptop's, whatever was chosen for when there is one.
[[nodiscard]] constexpr Use use(const Choice& c, bool monitor_there, bool lid_shut) noexcept {
    if (!monitor_there) return {};
    if (lid_shut || c.show == Show::Monitor) return {.laptop = false};
    if (c.show == Show::Laptop) return {.monitor = false};
    if (c.show == Show::Same) return {.same = true};
    return {.monitor_first = c.monitor_main, .second_left = c.monitor_main != c.monitor_left};
}

}  // namespace fbx::xserver::screens
