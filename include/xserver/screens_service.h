// SPDX-License-Identifier: MIT
#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/screens.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace fbx::xserver {

// com.freebsdx.Screens — both screens or one, the same on both, which is the main one and
// where the other stands (protocol/display.h). What's lit is `screens::use`.
class ScreensService {
public:
    struct Size { uint32_t w{0}, h{0}; };
    struct Hooks {
        // The monitor that's plugged in, used or not: its key (0: none), and what it says of itself.
        std::function<uint64_t()>                    monitor;
        std::function<std::string()>                 name;
        std::function<Size(bool of_monitor)>         size;       // as it is used, or would be
        std::function<bool()>                        can_same;
        std::function<bool()>                        lid_shut;
        std::function<bool(const screens::Use&)>     use;        // whether the screens took it
        std::function<void(bool of_monitor, float)>  scale;      // (a screen that's off: nothing)
    };
    static void init(Hooks hooks) noexcept;
    // A monitor came or went, or the lid moved: the screens as they're to be now, and told to all.
    static void changed() noexcept;
    // Once a second: back to the choice before, when nobody kept the new one.
    static void poll(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept;

    static bool set(screens::Choice choice) noexcept;            // for the shortcut too
    [[nodiscard]] static shared::ScreensState state() noexcept;
    // A screen's scale, saved: false for one that isn't offered. mainIsMonitor: which is output 0.
    static bool setScale(bool of_monitor, uint32_t pct) noexcept;
    [[nodiscard]] static bool mainIsMonitor() noexcept;

    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
