#pragma once

#include "shared/protocol.h"
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace fbx::xserver {

// The game controllers plugged in (evdev devices with BTN_GAMEPAD and axes), wherever they
// come from: found with look(), as often as one likes, opened as the seat opens the keyboard
// (/dev/input is root's alone), and gone when they are unplugged. Axes come out as -1000 to
// 1000, triggers as 0 to 1000.
class GamepadManager {
public:
    struct Hooks {
        std::function<std::vector<int>()> there;     // N of each /dev/input/eventN that is one
        std::function<int(int n)>         open;      // its file, or -1
        std::function<void(int fd)>       close;
    };
    // `there` as the kernel says it, without opening any (sysctl kern.evdev.input).
    static std::vector<int> plugged() noexcept;

    explicit GamepadManager(Hooks hooks) : hooks_(std::move(hooks)) {}
    GamepadManager(const GamepadManager&) = delete;
    GamepadManager& operator=(const GamepadManager&) = delete;
    ~GamepadManager() noexcept;

    // Opens those that are new; their files, for the event loop.
    [[nodiscard]] std::vector<int> look() noexcept;

    struct Read {
        std::vector<shared::InputMessage> messages;
        bool gone = false;       // unplugged: `fd` is closed after this (take it off the loop first)
    };
    [[nodiscard]] Read read(int fd) noexcept;
    // What it held down let go, and its file closed.
    std::vector<shared::InputMessage> drop(int fd) noexcept;
    [[nodiscard]] std::vector<int> fds() const;

private:
    struct AxisInfo {
        int32_t  minimum;
        int32_t  maximum;
        uint32_t logical_id; // 0=LX,1=LY,2=RX,3=RY,4=LT,5=RT,6=DpadX,7=DpadY
    };
    struct Dev {
        int                               n = -1;             // of its eventN
        uint32_t                          idx = 0;            // the first controller is 0, also after it was unplugged
        std::unordered_map<int, AxisInfo> axes;               // evdev ABS_* → AxisInfo
        std::set<int32_t>                 down;               // buttons
        std::map<int32_t, int32_t>        off;                // axes not at rest
    };
    static int absToLogical(int abs_code) noexcept;

    Hooks                hooks_;
    std::map<int, Dev>   devices_;       // by file
    std::map<int, int>   refused_;       // N → looks to skip before it's tried again
};

} // namespace fbx::xserver
