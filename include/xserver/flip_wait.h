// SPDX-License-Identifier: MIT
// Which outputs' last frames aren't on their screens yet.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>

namespace fbx::xserver {

// A frame is drawn for all outputs at once, and the kernel refuses one for an output that
// is still to show its last (EBUSY). So the next is drawn when all of them have: waiting
// for the first output only, a second screen lost every frame that came a little early.
class FlipWait {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr size_t kMost = 8;

    // For the kernel's word that it's shown; null for an output beyond those kept.
    [[nodiscard]] bool* flag(size_t output) noexcept { return output < kMost ? &waiting_[output] : nullptr; }
    void sent(size_t output, Clock::time_point now = Clock::now()) noexcept {
        if (output >= kMost) return;
        waiting_[output] = true;
        sent_ = now;
    }
    [[nodiscard]] bool any() const noexcept { return std::ranges::any_of(waiting_, [](bool w) { return w; }); }
    // Since the last one was sent.
    [[nodiscard]] Clock::duration waited(Clock::time_point now = Clock::now()) const noexcept { return now - sent_; }
    // Not to be waited for any more: the word of it was lost, or never comes.
    void forget() noexcept { waiting_.fill(false); }

private:
    std::array<bool, kMost> waiting_{};
    Clock::time_point sent_{};
};

}  // namespace fbx::xserver
