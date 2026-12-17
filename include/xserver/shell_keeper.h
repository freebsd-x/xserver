#pragma once
// Whether, and how soon, the shell is started again when it has ended by itself: at
// once the first time, then a little later each time; not at all after the kMost-th end
// within kWithin (it would only go on).
// Pure: the time comes in, the wait comes out.
#include <chrono>
#include <deque>
#include <optional>

namespace fbx::xserver {

class ShellKeeper {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kWithin{60};
    static constexpr size_t kMost = 4;   // the fourth end within a minute is the last

    // A session begins: what happened in the one before doesn't count.
    void begin() noexcept { ends_.clear(); }

    // It ended. How long to wait before another, or nothing: leave it.
    [[nodiscard]] std::optional<std::chrono::seconds> ended(Clock::time_point now) {
        while (!ends_.empty() && now - ends_.front() > kWithin) ends_.pop_front();
        ends_.push_back(now);
        if (ends_.size() >= kMost) return std::nullopt;
        return std::chrono::seconds(2 * (ends_.size() - 1));   // 0, 2, 4
    }

private:
    std::deque<Clock::time_point> ends_;
};

}  // namespace fbx::xserver
