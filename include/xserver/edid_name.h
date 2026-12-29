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

}  // namespace fbx::xserver
