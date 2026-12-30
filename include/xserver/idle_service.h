#pragma once

#include "shared/protocol.h"
#include "xserver/idle_policy.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>

namespace fbx::xserver {

// com.freebsdx.Idle — what happens when nobody touches the machine: dim, lock, screen
// off (idle_policy.h), and apps holding that off while a video plays. Event loop only.
class IdleService {
public:
    struct Hooks {
        std::function<void(idle::Phase)> set_phase;   // make the screen so
        std::function<bool()> held;                   // keep-awake, presentation mode
        std::function<bool()> at_greeter;
        std::function<bool()> working;                // music, files being copied: no sleep, but the screen goes dark
    };
    static void init(Hooks hooks) noexcept;

    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;

    // Any input. True if it only woke a dark screen: it goes no further (a key pressed
    // to wake it is no part of a password, nor for whatever has the focus).
    // Input: not idle. why: what it was, logged if it wakes a dark screen.
    [[nodiscard]] static bool noteInput(const char* why) noexcept;

    static void tick() noexcept;   // once a second

    // The laptop's lid closed or opened. Closed: dark at once (and locked if auto-lock
    // is on); input meanwhile does not light it. Opened: as any input.
    static void setLid(bool closed) noexcept;
    [[nodiscard]] static bool lidClosed() noexcept;
    static void onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept;

    [[nodiscard]] static idle::Phase phase() noexcept;
};

}  // namespace fbx::xserver
