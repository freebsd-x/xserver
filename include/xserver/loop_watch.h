#pragma once
// Says in the log when the desktop stood still: for a quarter of a second or more nothing was
// drawn and no key was read. With what it was busy with, and whether that worked or only waited
// (for a disk, another program, or its turn on a busy processor). A line every ten seconds at most.
#include <chrono>
#include <optional>
#include <string>

namespace fbx::xserver {

class LoopWatch {
public:
    using Clock = std::chrono::steady_clock;
    using ms = std::chrono::milliseconds;
    static constexpr ms kStill{250}, kQuiet{10000};

    // The loop slept until `now`, and should have been woken after `due` at the latest.
    // `pages`: how many of its own it waited for the disk to bring back, meanwhile.
    std::optional<std::string> woke(Clock::time_point slept, Clock::time_point now, ms due, long pages = 0) {
        const auto late = std::chrono::duration_cast<ms>(now - slept) - due;
        if (late < kStill || late >= kQuiet) return std::nullopt;       // (longer: the computer slept)
        return say(now, late, pages > 0 ? "it woke late, with " + std::to_string(pages) + " pages read from disk" : "it woke late");
    }
    // `what` was done from `from` to `now`, with `own` of that spent working.
    std::optional<std::string> did(const char* what, long id, Clock::time_point from, Clock::time_point now, ms own) {
        const auto took = std::chrono::duration_cast<ms>(now - from);
        if (took < kStill) return std::nullopt;
        return say(now, took, std::string(what) + " " + std::to_string(id) + ", working for " + std::to_string(own.count()) + " ms of it");
    }

private:
    std::optional<std::string> say(Clock::time_point now, ms still, const std::string& why) {
        if (said_ && now - *said_ < kQuiet) { ++more_; return std::nullopt; }
        said_ = now;
        std::string s = "the desktop stood still for " + std::to_string(still.count()) + " ms: " + why;
        if (more_) s += " (and " + std::to_string(more_) + " more since the last line)";
        more_ = 0;
        return s;
    }
    std::optional<Clock::time_point> said_;
    int more_ = 0;
};

}  // namespace fbx::xserver
