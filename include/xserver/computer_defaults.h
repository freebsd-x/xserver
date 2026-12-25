#pragma once
// What this computer was set up with (the installer's first-start file): the language and the
// keyboard for the sign-in screen, and for each person's desktop until they choose their own.
// The keyboard matters most: a password is typed at the sign-in screen as it was made.
#include "xserver/keymap.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace fbx::xserver {

struct ComputerDefaults { std::string locale, layout, variant; };      // "": the file doesn't say

// Lines "name=value"; what isn't understood is left out, as if it weren't there.
inline ComputerDefaults readComputerDefaults(std::string_view text) {
    ComputerDefaults d;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view l = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (l.starts_with("locale=")) d.locale = l.substr(7);
        if (!l.starts_with("keyboard=")) continue;
        const std::string_view k = l.substr(9);                         // "us", "us:dvorak"
        const size_t colon = k.find(':');
        const std::string layout(k.substr(0, colon)), variant(colon == std::string_view::npos ? std::string_view{} : k.substr(colon + 1));
        if (keymap::isValidLayout(layout) && keymap::isValidVariant(variant)) { d.layout = layout; d.variant = variant; }
    }
    return d;
}

// Read once: it's written when the computer is set up. (FBX_FIRST_START: tests.)
inline const ComputerDefaults& computerDefaults() {
    static const ComputerDefaults d = [] {
        const char* p = std::getenv("FBX_FIRST_START");
        std::ifstream f(p && *p ? p : "/usr/local/etc/freebsdx/first-start");
        return readComputerDefaults(std::string{std::istreambuf_iterator<char>(f), {}});
    }();
    return d;
}

}  // namespace fbx::xserver
