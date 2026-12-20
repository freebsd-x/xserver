#pragma once

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Power — ACPI power management: suspend/hibernate/reboot,
// lid-close policy, sleep timeout, and AC/battery state broadcasting.
class PowerService {
public:
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Called from the main event loop timer (~30 s) to detect AC↔battery
    // transitions and broadcast PowerChanged to all connected clients.
    static void pollAndBroadcast() noexcept;
    // The battery nearly empty: said, then locked and asleep (battery_policy.h).
    static void batteryTick() noexcept;

    // Powers this computer off, or restarts it. Only for the shell and Settings.
    static void leave(bool restart) noexcept;

    // The lid was shut: what Settings > When Lid Closes says.
    static void lidClosed() noexcept;

    static shared::PowerState getPowerState() noexcept;
    static shared::PowerLidAction getLidPolicy() noexcept;
    static uint32_t getSleepTimeoutSeconds() noexcept;

private:
    static uint32_t               last_on_ac_;  // 0xFF = uninitialised
};

} // namespace fbx::xserver
