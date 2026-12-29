// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace fbx::xserver {

// What a monitor calls itself, from its description (EDID); empty if it doesn't say.
[[nodiscard]] inline std::string edidName(std::span<const uint8_t> edid) {
    for (size_t at = 54; at + 18 <= 128 && at + 18 <= edid.size(); at += 18) {
        if (edid[at] || edid[at + 1] || edid[at + 2] || edid[at + 3] != 0xfc) continue;
        std::string name;
        for (size_t i = at + 5; i < at + 18 && edid[i] != 0x0a; ++i)
            if (edid[i] >= 0x20 && edid[i] < 0x7f) name += static_cast<char>(edid[i]);
        while (name.ends_with(' ')) name.pop_back();
        return name;
    }
    return {};
}

// A television, not a computer monitor: many switch themselves off a while after
// the picture stops, and then only their own remote brings them back (nothing
// here can: no CEC). So when the screen goes dark one is shown black, not
// switched off. Told by its name ("LG TV", "SONY TV", "Philips FTV", "SAMSUNG"),
// and only one with a television's extension block (CEA-861) counts.
[[nodiscard]] inline bool isTelevision(std::span<const uint8_t> edid) {
    if (edid.size() < 256 || edid[126] == 0 || edid[128] != 0x02) return false;
    const std::string name = edidName(edid);
    for (size_t at = 0; (at = name.find("TV", at)) != std::string::npos; at += 2)
        if (at + 2 == name.size() || name[at + 2] == ' ') return true;   // (a word that ends in TV)
    for (const char* brand : {"SAMSUNG", "SONY", "HISENSE", "TCL", "VIZIO", "PANASONIC", "TOSHIBA-TV"})
        if (name == brand) return true;
    return false;
}

}  // namespace fbx::xserver
