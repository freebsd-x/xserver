#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

// Pure parser for `pkg upgrade -n` output, shared by com.freebsdx.Packages and
// com.freebsdx.PkgUpdates. Extracts the "name: old -> new" upgrade lines.
// Dependency-free / unit-testable (running pkg lives in the services).
namespace fbx::xserver::pkg {

struct Upgrade {
    std::string name;
    std::string old_ver;
    std::string new_ver;
};

namespace detail {
inline std::string_view trim(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}
inline std::string_view firstToken(std::string_view s) {
    size_t e = 0;
    while (e < s.size() && s[e] != ' ' && s[e] != '\t' && s[e] != '[') ++e;
    return s.substr(0, e);
}
}  // namespace detail

// Parse one upgrade line ("\tcurl: 8.1.0 -> 8.2.0" possibly with a trailing
// annotation). Returns false if the line isn't an upgrade line.
inline bool parseLine(std::string_view line, Upgrade& out) noexcept {
    size_t arrow = line.find(" -> ");
    if (arrow == std::string_view::npos) return false;
    size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon > arrow) return false;

    auto name = detail::trim(line.substr(0, colon));
    auto oldv = detail::trim(line.substr(colon + 1, arrow - (colon + 1)));
    auto newv = detail::firstToken(detail::trim(line.substr(arrow + 4)));
    if (name.empty() || oldv.empty() || newv.empty()) return false;
    out = {std::string(name), std::string(oldv), std::string(newv)};
    return true;
}

inline std::vector<Upgrade> parseUpgrades(std::string_view text) noexcept {
    std::vector<Upgrade> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string_view line = text.substr(pos, nl == std::string_view::npos
                                                     ? std::string_view::npos : nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() + 1 : nl + 1;
        Upgrade u;
        if (parseLine(line, u)) out.push_back(std::move(u));
    }
    return out;
}

// What's out of date, by the catalogue that `pkg upgrade` installs from; no root and no network.
// (Without -R pkg compares with /usr/ports where there is one: it told of updates that weren't
// to be had, and took longer than it was given, so each time it was another number of them.)
inline constexpr std::array<const char*, 5> kOutdated{"pkg", "version", "-vRl", "<", "-U"};
// It says a line each: "tailscale-1.106.4_1   <   needs updating (remote has 1.106.6)".
// The new version is there only when pkg's catalogue knows it (else it's "").
inline bool parseOutdatedLine(std::string_view line, Upgrade& out) noexcept {
    line = detail::trim(line);
    const size_t sp = line.find_first_of(" \t");
    if (sp == std::string_view::npos) return false;
    if (detail::trim(line.substr(sp)).substr(0, 1) != "<") return false;
    const std::string_view pkgver = line.substr(0, sp);
    const size_t dash = pkgver.rfind('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 == pkgver.size()) return false;
    std::string_view newv;
    if (size_t r = line.find("remote has "); r != std::string_view::npos) {
        newv = line.substr(r + 11);
        newv = newv.substr(0, newv.find(')'));
    }
    out = {std::string(pkgver.substr(0, dash)), std::string(pkgver.substr(dash + 1)), std::string(detail::trim(newv))};
    return true;
}

inline std::vector<Upgrade> parseOutdated(std::string_view text) noexcept {
    std::vector<Upgrade> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        Upgrade u;
        if (parseOutdatedLine(text.substr(pos, nl - pos), u)) out.push_back(std::move(u));
        pos = nl + 1;
    }
    return out;
}

// Without FreeBSD-X itself: Settings installs that (freebsdx-update), not `pkg upgrade`.
inline std::vector<Upgrade> others(std::vector<Upgrade> ups) {
    std::erase_if(ups, [](const Upgrade& u) { return u.name == "freebsd-x" || u.name == "freebsd-x-kmod" || u.name == "freebsd-x-updates"; });
    return ups;
}

// What's out of date, a line each ("tailscale 1.106.4_1 → 1.106.6"), as many whole
// lines as fit in `room` bytes.
inline std::string describe(const std::vector<Upgrade>& ups, size_t room) {
    std::string text;
    for (const auto& u : ups) {
        std::string line = u.name + " " + u.old_ver + (u.new_ver.empty() ? "" : " \u2192 " + u.new_ver);
        if (text.size() + (text.empty() ? 0 : 1) + line.size() > room) break;
        if (!text.empty()) text += '\n';
        text += line;
    }
    return text;
}

}  // namespace fbx::xserver::pkg
