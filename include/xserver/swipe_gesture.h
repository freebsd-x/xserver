#pragma once
// Three- and four-finger swipes on a touchpad, for the desktop (as Windows 11 does):
// left or right switches apps (the Alt+Tab pictures follow the fingers, the one they
// stop at comes to the front when they lift); down shows the desktop, and up (or down
// again) puts the windows back. Two fingers are scrolling, which libinput doesn't
// report as a swipe; apps don't get these.
//
// The movement comes as libinput gives it (accelerated, about a pointer's pixels),
// times 100 (shared/protocol/core.h, GestureSwipeUpdate). Kept apart from the
// compositor so it can be tested without a touchpad.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include <vector>

namespace fbx::xserver {

class SwipeGesture {
public:
    // How far, in pointer pixels: a swipe up or down is one this long, mostly up or
    // down; each step through the apps is this far sideways.
    static constexpr float kDecide = 90.0f;
    static constexpr float kStep = 160.0f;

    enum class Ends { Nothing, Up, Down, Switched };

    void begin(int fingers) {
        on_ = fingers >= 3;
        dx_ = dy_ = 0.0f;
        steps_ = 0;
        sideways_ = false;
    }
    [[nodiscard]] bool on() const noexcept { return on_; }

    // A movement (x100). Returns a step through the apps: +1 right, -1 left, or 0.
    int update(int32_t dx100, int32_t dy100) {
        if (!on_) return 0;
        dx_ += static_cast<float>(dx100) / 100.0f;
        dy_ += static_cast<float>(dy100) / 100.0f;
        // Sideways once it's gone further sideways than up or down (then it stays so:
        // a hand drifting down while it goes through the apps isn't a swipe down).
        if (!sideways_ && std::fabs(dx_) >= kDecide * 0.5f && std::fabs(dx_) > std::fabs(dy_) * 1.5f) sideways_ = true;
        if (!sideways_) return 0;
        // (The first step at the first threshold, then one each kStep further.)
        const int want = static_cast<int>(std::trunc((std::fabs(dx_) + kStep - kDecide) / kStep)) * (dx_ < 0 ? -1 : 1);
        if (want == steps_) return 0;
        const int by = want > steps_ ? 1 : -1;
        steps_ += by;
        return by;
    }

    // The fingers lifted (or the swipe was cancelled: a finger more or fewer).
    Ends end(bool cancelled) {
        if (!on_) return Ends::Nothing;
        on_ = false;
        if (sideways_) return steps_ != 0 && !cancelled ? Ends::Switched : Ends::Nothing;
        if (cancelled || std::fabs(dy_) < kDecide || std::fabs(dy_) < std::fabs(dx_) * 1.5f) return Ends::Nothing;
        return dy_ < 0 ? Ends::Up : Ends::Down;   // (y grows downwards)
    }
    // Whether going through the apps was started (for "Esc"-like ends: cancelled).
    [[nodiscard]] bool stepped() const noexcept { return steps_ != 0; }

private:
    bool on_ = false, sideways_ = false;
    float dx_ = 0, dy_ = 0;
    int steps_ = 0;
};

// The desktop shown: the windows that were put away for it, the one in front first,
// to be put back as they were. Anything else changing them (one opened from the
// taskbar, a new one) leaves the rest where they are.
class DesktopShown {
public:
    [[nodiscard]] bool on() const noexcept { return !hidden_.empty(); }
    // `in_front_first`: the windows not minimized, the one in front first.
    void hide(std::vector<uint32_t> in_front_first) { hidden_ = std::move(in_front_first); }
    // What to bring back, the one at the back first (so the one in front ends in front);
    // only those still minimized (`still_down`).
    template <class StillDown>
    std::vector<uint32_t> putBack(StillDown still_down) {
        std::vector<uint32_t> out;
        for (auto it = hidden_.rbegin(); it != hidden_.rend(); ++it)
            if (still_down(*it)) out.push_back(*it);
        hidden_.clear();
        return out;
    }
    void forget() noexcept { hidden_.clear(); }

private:
    std::vector<uint32_t> hidden_;
};

}  // namespace fbx::xserver
