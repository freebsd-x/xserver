#pragma once
// xlogd's lines: "13:30:01.245 [xserver] ...", with a day line at the start and
// at each new day. A log without times couldn't say what happened when: a wake
// at night couldn't be matched to what woke it. Kept apart from the program so
// it can be tested.

#include <cstdio>
#include <ctime>
#include <string>
#include <string_view>

namespace fbx::xserver::xlogd {

// The line without its terminal colours (ESC [ ... letter): in a file they're noise.
inline std::string plain(std::string_view line) {
    std::string out;
    out.reserve(line.size());
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\033' && i + 1 < line.size() && line[i + 1] == '[') {
            std::size_t j = i + 2;
            while (j < line.size() && !(line[j] >= '@' && line[j] <= '~')) ++j;
            i = j;   // (the final letter too)
            continue;
        }
        if (line[i] == '\r') continue;
        out += line[i];
    }
    return out;
}

// "2026-12-20", the day a line is in (local time).
inline std::string day(std::time_t t) {
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char b[16];
    std::strftime(b, sizeof(b), "%Y-%m-%d", &tm);
    return b;
}

// "13:30:01.245 " + the plain line + "\n".
inline std::string stamped(std::string_view line, std::time_t t, int ms) {
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char b[24];
    const int n = std::snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d ", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
    return std::string(b, n > 0 ? static_cast<std::size_t>(n) : 0) + plain(line) + "\n";
}

// The line that opens the log and each new day: "=== 2026-12-20 (log started) ===".
inline std::string dayLine(std::time_t t, bool started) {
    return "=== " + day(t) + (started ? " (log started)" : "") + " ===\n";
}

// The name the n-th session before is kept under: FILE.1 (the one before) ... FILE.n.
inline std::string kept(const std::string& file, int n) { return file + "." + std::to_string(n); }
// This session's earlier part, once it passed the size it's held to.
inline std::string earlier(const std::string& file) { return file + ".earlier"; }

}  // namespace fbx::xserver::xlogd
