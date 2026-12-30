#pragma once

#include <cctype>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

// Files of fonts the user installs, and fc-list's lines about fonts.
namespace fbx::xserver::fontfiles {

// Between a line's fields: a name may have any mark in it that's typed ("|" too).
inline constexpr char kBetween = '\x01';

// ".pcf.gz", and no other packed file (every "x.tar.gz" was taken for a font).
inline bool packedPcf(std::string_view path) noexcept {
    constexpr std::string_view kEnd = ".pcf.gz";
    if (path.size() <= kEnd.size()) return false;
    const auto end = path.substr(path.size() - kEnd.size());
    for (size_t i = 0; i < kEnd.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(end[i])) != kEnd[i]) return false;
    return true;
}

// Where in `dir` a font called `name` goes: there, unless a different font has that name
// ("Regular.ttf" is many a family's): "Regular (2).ttf" then. `same(file)`: it's this font,
// maybe an older one, which the new takes the place of. "" when there's no place.
inline std::string placeFor(const std::string& dir, const std::string& name,
                            const std::function<bool(const std::string&)>& same) {
    const size_t dot = packedPcf(name) ? name.size() - 7 : name.rfind('.');
    const std::string stem = name.substr(0, dot), end = dot == std::string::npos ? "" : name.substr(dot);
    for (int n = 1; n < 100; ++n) {
        const std::string at = dir + "/" + (n == 1 ? name : stem + " (" + std::to_string(n) + ")" + end);
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::symlink_status(at, ec)) || same(at)) return at;
    }
    return "";
}

// The file in `dir` whose path was cut short to `cut` (a list's entry has room for so much), as
// `shorten` cuts them. "" if there's none, or more than one: which was meant isn't known then.
inline std::string wholePath(const std::string& dir, const std::string& cut, const std::function<std::string(const std::string&)>& shorten) {
    namespace fs = std::filesystem;
    std::string found;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string at = it->path().string();
        std::error_code no;
        if (at.size() <= cut.size() || !at.starts_with(cut) || !it->is_regular_file(no) || shorten(at) != cut) continue;
        if (!found.empty()) return "";
        found = at;
    }
    return found;
}

}  // namespace fbx::xserver::fontfiles
