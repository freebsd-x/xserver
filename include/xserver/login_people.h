#pragma once
// Who the sign-in screen lists, from a passwd entry: people, not system accounts.

#include <algorithm>
#include <string_view>

namespace fbx::xserver {

// uid 1000 up to "nobody" (65534, excluded), with a shell one can sign in with.
[[nodiscard]] inline bool signsIn(std::string_view uid, std::string_view shell) noexcept {
    if (uid.empty() || uid.size() > 9 || !std::ranges::all_of(uid, [](char c) { return c >= '0' && c <= '9'; })) return false;
    unsigned long n = 0;
    for (char c : uid) n = n * 10 + static_cast<unsigned long>(c - '0');
    if (n < 1000 || n >= 65534) return false;
    return !shell.empty() && !shell.ends_with("/nologin") && !shell.ends_with("/false");
}

}  // namespace fbx::xserver
