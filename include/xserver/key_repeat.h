#pragma once
// Keyboard repeat: a key held down types again and again. libinput reports a
// key's press and release only, so the compositor makes the repeats, for every
// app at once.
//
// A key held past the delay repeats every interval until it's let go, another
// key is pressed (that one repeats instead), or a modifier changes. Repeats are
// KeyPress events with state 2 (as evdev's), so nothing takes them for a new
// press where it matters (a shortcut recorder looks for 1). Not repeated: the
// modifiers and locks themselves, Esc, Print Screen, and anything with Alt or
// Super held (the compositor's and apps' shortcuts: Super+Q closing window
// after window).
#include "shared/protocol.h"
#include <chrono>
#include <optional>

namespace fbx::xserver {

class KeyRepeat {
public:
    using Clock = std::chrono::steady_clock;
    struct Config {
        std::chrono::milliseconds delay{500};
        std::chrono::milliseconds interval{33};   // ~30 a second
    };
    static constexpr int32_t kRepeatState = 2;

    void setConfig(Config c) noexcept { config_ = c; }
    [[nodiscard]] const Config& config() const noexcept { return config_; }

    // A key event as it came from the keyboard (repeats are ignored).
    void note(const shared::InputMessage& m, Clock::time_point now) noexcept {
        if (m.type_ != shared::InputEventType::KeyPress || m.value_b_ == kRepeatState) return;
        if (m.value_b_ == 0) {                        // released
            if (held_ && held_->value_a_ == m.value_a_) held_.reset();
            if (isModifier(m.value_a_)) held_.reset();
            return;
        }
        if (isModifier(m.value_a_) || !repeats(m)) { held_.reset(); return; }
        held_ = m;
        held_->value_b_ = kRepeatState;
        next_ = now + config_.delay;
    }

    // A repeat if one is due by now. A late call (a busy loop) gets one, not
    // all it missed: no burst of typing.
    [[nodiscard]] std::optional<shared::InputMessage> due(Clock::time_point now) noexcept {
        if (!held_ || now < next_) return std::nullopt;
        next_ += config_.interval;
        if (next_ <= now) next_ = now + config_.interval;
        return held_;
    }

    // Nothing is held any more (the seat went to another VT, input closed).
    void stop() noexcept { held_.reset(); }
    [[nodiscard]] bool holding() const noexcept { return held_.has_value(); }

    // Linux keycodes.
    static bool isModifier(int32_t key) noexcept {
        switch (key) {
            case 29: case 97:    // Ctrl
            case 42: case 54:    // Shift
            case 56: case 100:   // Alt, AltGr
            case 125: case 126:  // Super
            case 58: case 69: case 70:   // Caps, Num, Scroll Lock
                return true;
            default:
                return false;
        }
    }
    static bool repeats(const shared::InputMessage& m) noexcept {
        if (m.modifiers_ & (4u | 8u)) return false;   // Alt / Super: a shortcut
        return m.value_a_ != 1 && m.value_a_ != 99;   // Esc, Print Screen
    }

private:
    Config config_{};
    std::optional<shared::InputMessage> held_;
    Clock::time_point next_{};
};

// Whether a key's still held can be told only once what the keyboard said has been read. After
// a pause (something kept the loop for a while) a key's release may be waiting, unread: no
// repeat then, until the loop has gone round once more and a moment has passed: a key from a
// remote desktop is read in one round, and handled after the repeats of the next. (Once: a loop
// that's always this slow still repeats, and has read everything there was in between.)
class HeldForSure {
public:
    using Clock = KeyRepeat::Clock;
    static constexpr std::chrono::milliseconds kPause{100};      // (it's asked every 16 ms)
    static constexpr std::chrono::milliseconds kSettled{50};

    [[nodiscard]] bool ask(Clock::time_point now) noexcept {
        const bool paused = asked_ && now - *asked_ > kPause;
        asked_ = now;
        if (waiting_since_) {
            if (now - *waiting_since_ < kSettled) return false;
            waiting_since_.reset();
            return true;
        }
        if (paused) waiting_since_ = now;
        return !paused;
    }

private:
    std::optional<Clock::time_point> asked_;
    std::optional<Clock::time_point> waiting_since_;
};

} // namespace fbx::xserver
