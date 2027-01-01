#pragma once
// Which apps the shell starts because an app asks (ShellOpcode::LaunchWithFile), and with what.
// An app opens the file it's started with before it enters its sandbox, and the Terminal runs a
// script: one that may ask for any app on any file is in no sandbox at all.

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <string_view>

namespace fbx::xserver::launch_policy {

// The built-in apps that ask for one, by their executable. Any other app may not.
inline constexpr const char* kAskers[] = {"files", "settings", "clock", "assistant", "mail", "browser", "xwebview"};

inline bool isWeb(std::string_view s) { return s.starts_with("https://") || s.starts_with("http://"); }

// May `who` (one of kAskers, or "") have `app` started with `what`? `attachment`: is that a file
// Mail put out to be opened?
inline bool may(std::string_view who, std::string_view app, std::string_view what, const std::function<bool(std::string_view)>& attachment) {
    const auto is = [&](std::string_view id) { return app == id; };
    if (std::ranges::any_of(what, [](char c) { return static_cast<unsigned char>(c) < 0x20; }) && who != "files") return false;
    if (who == "files") return true;                        // (a file is opened in the app that's wanted)
    if (who == "settings")
        return (is("com.freebsdx.assistant") && what.starts_with("ask:answer=")) || (is("com.freebsdx.welcome") && what == "again") ||
               (is("com.freebsdx.texteditor") && what.starts_with('/'));   // (a licence)
    if (who == "clock") return is("com.freebsdx.assistant") && what.starts_with("ask:");
    if (who == "assistant")                                 // "Open Maps"; and what it asks the two to do
        return what.empty() ? !is("file") : (is("com.freebsdx.settings") || is("com.freebsdx.clock")) && what.starts_with("ask:");
    if (who == "mail")
        return (is("com.freebsdx.browser") && isWeb(what)) || (!is("com.freebsdx.terminal") && !is("file") && attachment && attachment(what));
    if (who == "browser" || who == "xwebview") {            // "Open in Chromium"
        constexpr std::string_view kChromium = "chromium:";
        if (!is("com.freebsdx.browser") || !what.starts_with(kChromium)) return false;
        what.remove_prefix(kChromium.size());
        return isWeb(what) || what.starts_with('/');
    }
    return false;
}

// What clicking an app's notification may start that app with: a name of something of its own
// ("mail:…", "chat:…"), never what it would take for a file, or for another app's request.
inline bool opensItself(std::string_view what) {
    if (what.empty()) return true;
    const size_t colon = what.find(':');
    if (colon == what.npos || colon == 0 || !std::ranges::all_of(what.substr(0, colon), [](char c) { return c >= 'a' && c <= 'z'; })) return false;
    for (const std::string_view not_this : {"ask", "chromium", "desktop", "file", "markup"}) if (what.substr(0, colon) == not_this) return false;
    return true;
}

}  // namespace fbx::xserver::launch_policy
