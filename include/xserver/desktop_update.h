#pragma once

#include "shared/protocol.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

// What freebsdx-update (run by xsessiond) left in /var/run/freebsdx-update.
namespace fbx::xserver::desktopupdate {

struct Status {
    shared::DesktopUpdateState state{};
    long pid = 0;   // of the one that wrote it
};

inline void copy(char* to, size_t size, std::string_view s) noexcept {
    const size_t n = std::min(s.size(), size - 1);
    std::memcpy(to, s.data(), n);
    std::memset(to + n, 0, size - n);
}

// `started`: when this desktop started. An update installed since then isn't running yet.
inline Status parse(std::string_view text, int64_t started) noexcept {
    using S = shared::DesktopUpdate;
    Status out;
    auto& st = out.state;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "state")
            st.state_ = value == "checking" ? S::Checking : value == "installing" ? S::Installing
                      : value == "available" ? S::Available : value == "current" ? S::UpToDate
                      : value == "installed" ? S::Restart : value == "failed" ? S::Failed : S::Unknown;
        else if (key == "pid")  out.pid = std::strtol(std::string(value).c_str(), nullptr, 10);
        else if (key == "when") st.when_ = std::strtoll(std::string(value).c_str(), nullptr, 10);
        else if (key == "installed") copy(st.installed_, sizeof(st.installed_), value);
        else if (key == "available") copy(st.available_, sizeof(st.available_), value);
        else if (key == "note")      copy(st.note_, sizeof(st.note_), value);
    }
    if (st.state_ == S::Restart && st.when_ < started) st.state_ = S::UpToDate;
    return out;
}

// Is it time to look again without being asked? Once a day; after a look that failed (no
// network yet), at the next hour's asking. `looked`: when the last one was, 0 never.
inline bool lookDue(int64_t now, int64_t looked, const shared::DesktopUpdateState& last) noexcept {
    using S = shared::DesktopUpdate;
    if (last.state_ == S::Checking || last.state_ == S::Installing) return false;
    if (looked > now) return true;                       // (the clock was wrong then)
    // Nowhere to look isn't a failure that passes by itself.
    const bool nowhere = std::string_view(last.note_, ::strnlen(last.note_, sizeof(last.note_))).starts_with("No signed update source");
    return now - looked >= (last.state_ == S::Failed && !nowhere ? 50 * 60 : 24 * 3600 - 30 * 60);
}

inline bool busy(shared::DesktopUpdate s) noexcept {
    return s == shared::DesktopUpdate::Checking || s == shared::DesktopUpdate::Installing;
}

}  // namespace fbx::xserver::desktopupdate
