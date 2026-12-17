#pragma once
// Whether the shell still answers. The desktop asks it every kEvery (ShellOpcode::Alive);
// the shell answers from the thread that draws its panels, so a panel that froze can't.
// No answer for kFrozen (kStarting, before its first: it may be slow to start) and the
// shell is to be stopped, for ShellKeeper to start another.
// Time the shell couldn't run doesn't count: stopped (a debugger, ^Z), or when the
// desktop itself didn't run (the machine slept, or the desktop was busy).
// Pure: the time comes in, what to do comes out.
#include <chrono>
#include <cstdint>
#include <optional>

namespace fbx::xserver {

class ShellWatch {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kEvery{2};
    static constexpr std::chrono::seconds kFrozen{10};
    static constexpr std::chrono::seconds kStarting{30};
    static constexpr std::chrono::seconds kGap{3};   // a tick later than this: we didn't run

    enum class Do { Nothing, Ask, Stop };

    // Another shell: watched from now.
    void begin(Clock::time_point now) noexcept {
        *this = ShellWatch{};
        since_ = last_tick_ = now;
    }

    // It ended (or was stopped): nothing to watch until another begins.
    void end() noexcept { *this = ShellWatch{}; }

    // Each tick (about a second). `stopped`: the shell is stopped, not frozen.
    [[nodiscard]] Do tick(Clock::time_point now, bool stopped = false) noexcept {
        if (!since_) return Do::Nothing;   // (not watching)
        const bool gap = now - last_tick_ > kGap;
        last_tick_ = now;
        if (stopped || gap) {              // time it couldn't run: from now on
            since_ = now;
            asked_.reset();
            return Do::Nothing;
        }
        if (now - *since_ >= (answered_once_ ? kFrozen : kStarting)) {
            since_.reset();                // (once: it's stopped, and another begins)
            return Do::Stop;
        }
        if (!asked_ || now - *asked_ >= kEvery) {
            asked_ = now;
            ++serial_;
            return Do::Ask;
        }
        return Do::Nothing;
    }

    // What to send with an Ask.
    [[nodiscard]] uint32_t serial() const noexcept { return serial_; }

    // It answered. An old serial (asked before a gap) counts too: it runs.
    void answered(uint32_t serial, Clock::time_point now) noexcept {
        if (!since_ || serial == 0 || serial > serial_) return;
        since_ = now;
        answered_once_ = true;
    }

    [[nodiscard]] bool watching() const noexcept { return since_.has_value(); }
    [[nodiscard]] bool answeredOnce() const noexcept { return answered_once_; }

private:
    std::optional<Clock::time_point> since_;   // when it last answered (or began, or could run again)
    std::optional<Clock::time_point> asked_;
    Clock::time_point last_tick_{};
    uint32_t serial_ = 0;
    bool answered_once_ = false;
};

}  // namespace fbx::xserver
