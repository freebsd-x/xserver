#pragma once
// Super pressed and let go on its own: the app launcher. Told on the release, as Super
// is half of other shortcuts too, and not if anything else was pressed, clicked or
// scrolled meanwhile, or it was held for longer than a tap.
// Pure: keys and the time come in, whether that was a tap comes out.
#include <chrono>
#include <cstdint>

namespace fbx::xserver {

class SuperTap {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kLongest{500};

    static bool isSuper(uint32_t code) noexcept { return code == 125 || code == 126; }   // left, right

    // A key down or up, and the modifiers down besides it.
    [[nodiscard]] bool key(uint32_t code, bool pressed, uint32_t other_modifiers, Clock::time_point now) noexcept {
        if (pressed) {
            down_ = isSuper(code) && down_ == 0 && other_modifiers == 0 ? code : 0;
            since_ = now;
            return false;
        }
        if (code != down_) return false;   // (a key let go that was down before Super)
        down_ = 0;
        return now - since_ <= kLongest;
    }
    // The mouse's buttons or wheel, a finger on the screen, the keyboard gone: not a tap.
    void cancel() noexcept { down_ = 0; }

private:
    uint32_t down_ = 0;   // the Super key that may be a tap yet
    Clock::time_point since_{};
};

}  // namespace fbx::xserver
