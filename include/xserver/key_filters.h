#pragma once
// Accessibility key filters, applied to the keyboard's keys before anything
// else sees them (InputManager), so modifiers, layouts and shortcuts all work
// on what comes out:
//
//  - Sticky keys: a modifier (Shift, Ctrl, Alt, Super) pressed and released
//    on its own stays down for the next key: its release is held back until
//    that key's. Tapped twice it stays down until tapped a third time.
//  - Slow keys: a key counts only once it has been held `delay`; let go
//    sooner, it never happened.
//  - Bounce keys: a key pressed again within `delay` of its release is
//    ignored, with its release.
//
// Pure: time comes in, keys come out. Each key event in gives none, one or
// more out; slow keys' presses come out of due() when their time is up.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace fbx::xserver {

// Shift 1, Ctrl 2, Alt 4 and Super 8, each held as long as either of its two keys is: with both
// Shifts down, letting one go ended the capitals.
class ModifierKeys {
public:
    uint32_t key(uint32_t code, bool pressed) noexcept {
        static constexpr uint32_t kKeys[8] = {42, 54, 29, 97, 56, 100, 125, 126};   // left and right, in turn
        for (unsigned i = 0; i < 8; ++i)
            if (kKeys[i] == code) down_ = static_cast<uint8_t>(pressed ? down_ | (1u << i) : down_ & ~(1u << i));
        uint32_t held = 0;
        for (unsigned m = 0; m < 4; ++m)
            if ((down_ >> (2 * m)) & 3u) held |= 1u << m;
        return held;
    }

private:
    uint8_t down_ = 0;
};

class KeyFilters {
public:
    using Clock = std::chrono::steady_clock;
    struct Key {
        uint32_t code;   // evdev
        bool pressed;
        bool operator==(const Key&) const = default;
    };
    struct Config {
        bool sticky = false, slow = false, bounce = false;
        std::chrono::milliseconds delay{300};   // slow and bounce keys
        bool operator==(const Config&) const = default;
    };

    void configure(const Config& c) {
        if (c == cfg_) return;
        cfg_ = c;
        if (!cfg_.slow) slow_.clear();
        if (!cfg_.bounce) released_.clear();
    }
    [[nodiscard]] const Config& config() const noexcept { return cfg_; }
    [[nodiscard]] bool active() const noexcept { return cfg_.sticky || cfg_.slow || cfg_.bounce; }

    static bool isModifier(uint32_t code) noexcept {
        switch (code) {
        case 42: case 54:    // Shift
        case 29: case 97:    // Ctrl
        case 56: case 100:   // Alt
        case 125: case 126:  // Super
            return true;
        default: return false;
        }
    }

    // A key from the keyboard: the keys to pass on.
    std::vector<Key> feed(Key k, Clock::time_point now) {
        std::vector<Key> out;
        if (cfg_.bounce && !bounce(k, now)) return out;
        if (cfg_.slow) {
            if (k.pressed) {
                if (!down_.contains(k.code)) slow_[k.code] = now + cfg_.delay;   // (not a repeat)
                return out;
            }
            if (slow_.erase(k.code)) return out;   // let go too soon: never pressed
            if (!down_.contains(k.code)) return out;
        }
        sticky(k, out);
        return out;
    }

    // Slow keys held long enough: their presses, now due.
    std::vector<Key> due(Clock::time_point now) {
        std::vector<Key> out;
        for (auto it = slow_.begin(); it != slow_.end();) {
            if (it->second <= now) {
                sticky(Key{it->first, true}, out);
                it = slow_.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }
    // When due() next has something (nothing pending: none).
    [[nodiscard]] std::optional<Clock::time_point> nextDue() const {
        std::optional<Clock::time_point> t;
        for (const auto& [code, at] : slow_) if (!t || at < *t) t = at;
        return t;
    }

    // Is this modifier latched or locked by sticky keys? (For a status display.)
    [[nodiscard]] bool held(uint32_t code) const noexcept { return mods_.contains(code); }

private:
    enum class Mod { Down, Used, Latched, Locked, Unlocking };

    // Bounce keys: false to drop it.
    bool bounce(const Key& k, Clock::time_point now) {
        if (k.pressed) {
            auto it = released_.find(k.code);
            if (!down_.contains(k.code) && it != released_.end() && now - it->second < cfg_.delay) {
                bounced_[k.code] = true;
                return false;
            }
            return true;
        }
        if (bounced_.erase(k.code)) return false;   // the bounced press's release
        released_[k.code] = now;
        return true;
    }

    void emit(const Key& k, std::vector<Key>& out) {
        if (k.pressed) down_[k.code] = true; else down_.erase(k.code);
        out.push_back(k);
    }

    void sticky(const Key& k, std::vector<Key>& out) {
        if (!cfg_.sticky) {
            if (!k.pressed && !mods_.empty()) {   // turned off while one was held: let it go
                releaseLatched(out, /*locked_too=*/true);
            }
            emit(k, out);
            return;
        }
        if (isModifier(k.code)) {
            auto it = mods_.find(k.code);
            if (k.pressed) {
                if (it == mods_.end()) { mods_[k.code] = Mod::Down; emit(k, out); return; }
                // Pressed again while latched (to lock) or locked (to let go): it's
                // still down as far as anyone knows.
                if (it->second == Mod::Latched) it->second = Mod::Locked;
                else if (it->second == Mod::Locked) it->second = Mod::Unlocking;
                return;
            }
            if (it == mods_.end()) { emit(k, out); return; }
            switch (it->second) {
            case Mod::Down:   it->second = Mod::Latched; return;   // on its own: stays down
            case Mod::Used:   mods_.erase(it); emit(k, out); return;   // held for a key: as usual
            case Mod::Locked: return;
            case Mod::Unlocking: mods_.erase(it); emit(k, out); return;
            case Mod::Latched: return;
            }
            return;
        }
        // Any other key: a modifier held down with it is in use, not latched.
        for (auto& [code, m] : mods_) if (m == Mod::Down && k.pressed) m = Mod::Used;
        emit(k, out);
        if (!k.pressed) releaseLatched(out, /*locked_too=*/false);   // its key is done
    }

    void releaseLatched(std::vector<Key>& out, bool locked_too) {
        for (auto it = mods_.begin(); it != mods_.end();) {
            if (it->second == Mod::Latched || (locked_too && it->second != Mod::Down && it->second != Mod::Used)) {
                emit(Key{it->first, false}, out);
                it = mods_.erase(it);
            } else {
                ++it;
            }
        }
    }

    Config cfg_;
    std::unordered_map<uint32_t, bool> down_;                // passed on as down
    std::unordered_map<uint32_t, Mod> mods_;                  // sticky keys' modifiers
    std::unordered_map<uint32_t, Clock::time_point> slow_;    // slow keys: pressed, due at
    std::unordered_map<uint32_t, Clock::time_point> released_;   // bounce keys: let go at
    std::unordered_map<uint32_t, bool> bounced_;             // bounce keys: a dropped press
};

}  // namespace fbx::xserver
