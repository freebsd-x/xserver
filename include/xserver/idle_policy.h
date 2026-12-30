#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>

// What the screen should be doing after so long without input: the decisions only, so
// they can be tested without a screen. IdleService acts on them.
//
// One sequence, as GNOME and KDE have it: the screen dims, the lock screen comes up,
// the screen goes dark. Each delay can be off (0 = never).
namespace fbx::xserver::idle {

enum class Phase : uint8_t { Active, Dim, Off };

struct Settings {
    uint32_t lock_secs = 0;         // without input before locking (0 = never)
    uint32_t off_secs = 0;          // before the screen goes dark (0 = never)
    uint32_t locked_off_secs = 30;  // the same, once it's locked: nobody's working at it
    uint32_t sleep_secs = 0;        // before the computer sleeps (0 = never)
};

struct Now {
    uint32_t idle_secs = 0;         // since the last input
    uint32_t work_secs = UINT32_MAX;   // since it was last at work by itself: music, files being copied (0: it is now)
    uint32_t locked_secs = 0;       // since it was locked (if it is)
    bool locked = false;
    bool held = false;              // something (a video) holds idle off
    bool at_greeter = false;        // nobody's logged in: nothing to lock
    bool lid_closed = false;        // the laptop's lid: nobody can see the screen
    bool slept = false;             // it slept since the last input: once is enough
};

// A warning before either, while it can still be called off with a key.
inline constexpr uint32_t kDimSecs = 15;

struct Decision {
    Phase phase = Phase::Active;
    bool lock = false;
    bool sleep = false;
};

inline Decision decide(const Settings& s, const Now& n) noexcept {
    Decision d;
    // Once per quiet spell: woken by something other than a key (the power button, the
    // network), the time without input is still long past, and it would sleep again at once.
    // Not at the login screen: nobody there has asked for it.
    // (Nor in the middle of a song or of copying files: from the end of that.)
    d.sleep = s.sleep_secs != 0 && std::min(n.idle_secs, n.work_secs) >= s.sleep_secs && !n.held && !n.slept && !n.at_greeter;
    // Lid closed: dark at once, whatever holds it on; locked too where it would lock
    // by itself (auto-lock on), as when walking away.
    if (n.lid_closed) {
        d.phase = Phase::Off;
        d.lock = !n.locked && !n.at_greeter && s.lock_secs != 0;
        return d;
    }
    // It was dimmed as a warning before it locked by itself (dimmedBefore).
    const auto dimmedBefore = [](uint32_t at) { return at > 2 * kDimSecs; };
    if (n.locked) {
        // Locked by itself, and nobody has touched it since: it was dimmed for that, and
        // stays so till it goes dark. (Lighting up for the lock screen showed it to nobody.)
        if (s.lock_secs != 0 && dimmedBefore(s.lock_secs) && n.idle_secs + 2 >= n.locked_secs + s.lock_secs) d.phase = Phase::Dim;
        // Nothing holds a locked screen on. (Locked by hand: from then, or the last input.)
        if (s.off_secs == 0) return d;
        if (std::min(n.idle_secs, n.locked_secs) >= s.locked_off_secs) d.phase = Phase::Off;
        // Dark already when the lock came: it stays so.
        else if (n.idle_secs >= s.off_secs && s.lock_secs > s.off_secs) d.phase = Phase::Off;
        return d;
    }
    if (n.held) return d;
    const uint32_t lock = n.at_greeter ? 0 : s.lock_secs;
    if (lock != 0 && n.idle_secs >= lock) d.lock = true;
    // Both at once: the lock screen comes first, and goes dark in its own time.
    if (s.off_secs != 0 && n.idle_secs >= s.off_secs && !(lock != 0 && lock <= s.off_secs && n.idle_secs >= lock)) {
        d.phase = Phase::Off;
        return d;
    }
    const auto soon = [&](uint32_t at) { return dimmedBefore(at) && n.idle_secs + kDimSecs >= at; };
    if (soon(s.off_secs) || (d.lock ? dimmedBefore(lock) : soon(lock))) d.phase = Phase::Dim;   // (locking: no lighting up for it)
    return d;
}

// A dark screen isn't woken by a mouse that only trembles (an optical one on a shiny
// desk moves a unit by itself now and then), as macOS and GNOME have it: the pointer
// must move more than kWakeTravel within kWakeWindow. Any key, button or wheel wakes it.
inline constexpr int kWakeTravel = 4;   // units (pixels, about)
inline constexpr std::chrono::milliseconds kWakeWindow{1000};

class Tremor {
public:
    using Clock = std::chrono::steady_clock;
    // True: too small to wake it (so far).
    bool ignore(int dx, int dy, Clock::time_point now) noexcept {
        if (now - last_ > kWakeWindow) travel_ = 0;
        last_ = now;
        travel_ += std::abs(dx) + std::abs(dy);
        if (travel_ <= kWakeTravel) return true;
        travel_ = 0;
        return false;
    }
private:
    Clock::time_point last_{};
    int travel_ = 0;
};

}  // namespace fbx::xserver::idle
