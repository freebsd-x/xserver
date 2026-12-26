#pragma once

// "Reset my settings" (roadmap 21): one person's desktop and apps set up as at first. Files,
// notes, mail, bookmarks and passwords aren't settings, and stay.
//
// The desktop writes its settings while it runs, so it only leaves a word of what was asked
// for (ask()) and starts again; apply() does it then, before anything has been read. What's
// set aside is kept for 30 days, in ~/.local/state/freebsdx/before-reset/<when>, and can be put back.
// Files are moved one by one: after a power cut in the middle the next start goes on with it.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "shared/app_data.h"

namespace fbx::xserver::reset {

namespace fs = std::filesystem;
inline constexpr int64_t kKeptSeconds = 30 * 86400;

struct Places {
    fs::path config;     // ~/.config/freebsd-x
    fs::path desktop;    // ~/.local/share/freebsdx/desktop
    fs::path state;      // ~/.local/state/freebsdx
};
inline Places places() {
    const char* s = std::getenv("XDG_STATE_HOME");
    const std::string home = shared::appdata::home();
    return {home + "/.config/freebsd-x", shared::appdata::dirOf(shared::appdata::kDesktop, false),
            (s && *s == '/' ? std::string(s) : home + "/.local/state") + "/freebsdx"};
}

// Settings that stay as they are, by the start of their name: what keeps somebody safe
// (blocked camera, screen lock, firewall, limits), able to use the desktop (accessibility,
// the keys a password is typed with), and connected; and what isn't a setting.
inline constexpr std::string_view kStay[] = {
    "privacy.", "location.", "firewall.", "adblock.", "screenlock.", "applimit.", "a11y.", "captions.", "colorfilter.", "monoaudio.",
    "keymap.", "ime.", "timezone", "clock.", "airplane.", "net.", "dnsconfig.", "gps.", "backup.", "update.", "shell.updates", "welcome."};
inline bool stays(std::string_view key) {
    return std::ranges::any_of(kStay, [&](std::string_view s) { return key.starts_with(s); });
}

// What goes, whole. (The Assistant's settings stay: its server was typed in by hand.)
struct Item { fs::path at; std::string name; };        // where it is, and what it's called set aside
inline std::vector<Item> items(const Places& p) {
    std::vector<Item> out{{p.config / "media-folders", "media-folders"}, {p.desktop / "theme", "theme"},
                          {p.desktop / "app-permissions", "app-permissions"}, {p.state / "shell", "shell"}};
    return out;
}
inline constexpr std::string_view kAppsKept[] = {"com.freebsdx.assistant"};

namespace detail {
using Settings = std::map<std::string, std::string>;
inline Settings read(const fs::path& f) {
    Settings out;
    std::ifstream in(f);
    for (std::string l; std::getline(in, l);)
        if (const size_t eq = l.find('='); eq != l.npos) out[l.substr(0, eq)] = l.substr(eq + 1);
    return out;
}
inline bool write(const fs::path& f, const std::string& text) {
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    const fs::path tmp = f.string() + ".new";
    {
        std::ofstream o(tmp, std::ios::trunc);
        o << text;
        if (!o.flush()) return false;
    }
    fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, ec);
    fs::rename(tmp, f, ec);
    return !ec;
}
inline std::string text(const Settings& s) {
    std::string out;
    for (const auto& [k, v] : s) out += k + "=" + v + "\n";
    return out;
}
// A rename; nothing there is no fault, and what's at `to` already is left (done before).
inline bool move(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(from, ec)) || fs::exists(fs::symlink_status(to, ec))) return true;
    fs::create_directories(to.parent_path(), ec);
    fs::rename(from, to, ec);
    return !ec;
}
inline std::vector<std::string> names(const fs::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path().filename().string());
    std::ranges::sort(out);
    return out;
}
inline std::optional<int64_t> number(std::string_view s) {
    if (s.empty() || s.size() > 12 || s.find_first_not_of("0123456789") != s.npos) return std::nullopt;
    return std::stoll(std::string(s));
}
}  // namespace detail

inline fs::path asideRoot(const Places& p) { return p.state / "before-reset"; }
inline fs::path askedFile(const Places& p) { return p.state / "reset-asked"; }

// When the settings that can be put back were set aside (the newest); 0: there are none.
inline int64_t lastReset(const Places& p, int64_t now) {
    int64_t last = 0;
    std::error_code ec;
    for (const auto& n : detail::names(asideRoot(p)))
        if (const auto t = detail::number(n); t && now - *t < kKeptSeconds && fs::exists(asideRoot(p) / n / "whole", ec)) last = std::max(last, *t);
    return last;
}

enum class What : uint8_t { Reset, PutBack };
inline bool ask(const Places& p, What w, int64_t now) {
    if (w == What::PutBack) {
        const int64_t last = lastReset(p, now);
        return last && detail::write(askedFile(p), "back " + std::to_string(last) + "\n");
    }
    return detail::write(askedFile(p), "reset " + std::to_string(now) + "\n");
}

namespace detail {
inline bool setAside(const Places& p, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to, ec);
    fs::permissions(asideRoot(p), fs::perms::owner_all, ec);
    bool ok = true;
    const fs::path config = p.config / "config";
    if (fs::exists(config, ec) && !fs::exists(to / "config", ec)) {
        std::ifstream in(config);
        std::ostringstream all;
        all << in.rdbuf();
        ok = write(to / "config", all.str());
    }
    if (!ok) return false;                              // (nothing is taken away that isn't kept)
    Settings left = read(to / "config");
    std::erase_if(left, [](const auto& s) { return !stays(s.first); });
    if (fs::exists(to / "config", ec)) ok = write(config, text(left));
    for (const auto& i : items(p)) ok = move(i.at, to / i.name) && ok;
    for (const auto& app : names(p.config / "app-settings"))
        if (std::ranges::find(kAppsKept, app) == std::end(kAppsKept)) ok = move(p.config / "app-settings" / app, to / "app-settings" / app) && ok;
    return write(to / "whole", "") && ok;
}

// The old ones back, for those made since. What stays in a reset is as it is now: a camera
// blocked in between isn't let on again.
inline bool putBack(const Places& p, const fs::path& from) {
    std::error_code ec;
    if (!fs::exists(from / "whole", ec)) return false;
    bool ok = true;
    if (fs::exists(from / "config", ec)) {
        Settings s = read(from / "config"), now = read(p.config / "config");
        std::erase_if(s, [](const auto& e) { return stays(e.first); });
        for (const auto& [k, v] : now) if (stays(k)) s[k] = v;
        ok = write(p.config / "config", text(s));
    }
    const auto back = [&](const fs::path& kept, const fs::path& at) {
        if (!fs::exists(fs::symlink_status(kept, ec))) return;          // (none then; or back already)
        fs::remove_all(at, ec);
        fs::create_directories(at.parent_path(), ec);
        fs::rename(kept, at, ec);
        ok = ok && !ec;
    };
    for (const auto& i : items(p)) back(from / i.name, i.at);
    for (const auto& app : names(from / "app-settings")) back(from / "app-settings" / app, p.config / "app-settings" / app);
    if (ok) fs::remove_all(from, ec);
    return ok;
}
}  // namespace detail

// At the desktop's start, before anything is read. What was done, for the log ("": nothing).
inline std::string apply(const Places& p, int64_t now) {
    std::error_code ec;
    for (const auto& n : detail::names(asideRoot(p)))
        if (const auto t = detail::number(n); t && now - *t >= kKeptSeconds) fs::remove_all(asideRoot(p) / n, ec);
    std::string word, when;
    {
        std::ifstream in(askedFile(p));
        if (!(in >> word >> when)) { in.close(); fs::remove(askedFile(p), ec); return {}; }
    }
    const auto t = detail::number(when);
    bool ok = false;
    if (t && word == "reset") ok = detail::setAside(p, asideRoot(p) / when);
    else if (t && word == "back") ok = detail::putBack(p, asideRoot(p) / when);
    fs::remove(askedFile(p), ec);                       // (once: a disk that fails isn't tried at every start)
    if (!ok) return "Resetting the settings failed in part: " + word + " " + when;
    return word == "reset" ? "Settings reset; the old ones are kept for 30 days" : "The settings from before the reset are back";
}

}  // namespace fbx::xserver::reset
