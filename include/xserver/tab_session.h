#pragma once
// The Browser's tabs kept for later (fetch_broker.cc): those closed, to be opened again
// (Ctrl+Shift+T), and those open, for the next start. A tab's state is the browser's own
// text (its history and where it is in it). No files or sockets here: tested on its own
// (tests/unit/tab_session_test.cc).

#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::tabsession {

inline constexpr size_t kMostClosed = 25;           // the oldest go
inline constexpr size_t kMostTabs = 100;            // in a session
inline constexpr size_t kMostState = 256 * 1024;    // a tab's
inline constexpr std::string_view kMagic = "xweb-session 1\n";

// "<length>\n<state>" each: a state can hold any byte.
inline std::string pack(const std::vector<std::string>& states) {
    std::string out;
    for (const std::string& s : states) out += std::to_string(s.size()) + "\n" + s;
    return out;
}

// As many whole ones as there are (at most `most`); a damaged end is left out.
inline std::vector<std::string> unpack(std::string_view text, size_t most = kMostTabs) {
    std::vector<std::string> out;
    while (!text.empty() && out.size() < most) {
        const size_t eol = text.find('\n');
        if (eol == std::string_view::npos || eol == 0 || eol > 7) break;
        size_t n = 0;
        for (char c : text.substr(0, eol)) {
            if (c < '0' || c > '9') return out;
            n = n * 10 + static_cast<size_t>(c - '0');
        }
        text.remove_prefix(eol + 1);
        if (n == 0 || n > kMostState || n > text.size()) break;
        out.emplace_back(text.substr(0, n));
        text.remove_prefix(n);
    }
    return out;
}

// The session file: the magic, then the open tabs' states.
inline std::string sessionFile(const std::vector<std::string>& states) {
    return std::string(kMagic) + pack(states);
}
inline std::vector<std::string> readSession(std::string_view text) {
    if (!text.starts_with(kMagic)) return {};
    return unpack(text.substr(kMagic.size()));
}

// A tab closed: kept, the newest last.
inline void pushClosed(std::deque<std::string>& closed, std::string state) {
    if (state.empty() || state.size() > kMostState) return;
    closed.push_back(std::move(state));
    while (closed.size() > kMostClosed) closed.pop_front();
}

}  // namespace fbx::xserver::tabsession
