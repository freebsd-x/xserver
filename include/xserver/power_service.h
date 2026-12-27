#pragma once

#include "shared/protocol.h"
#include <atomic>
#include <memory>
#include <string>
#include <utility>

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
    enum class Leave { Off, Restart, Recovery };       // (Recovery: a restart that starts it, once)
    static void leave(Leave how) noexcept;

    // The lid was shut: what Settings > When Lid Closes says.
    static void lidClosed() noexcept;

    static shared::PowerState getPowerState() noexcept;
    static shared::PowerLidAction getLidPolicy() noexcept;
    static uint32_t getSleepTimeoutSeconds() noexcept;

    // On battery now (a laptop unplugged). Before the first poll, read now.
    [[nodiscard]] static bool onBattery() noexcept;
    // A setting a laptop has one of for each (screen off, sleep): on battery, `key`.battery
    // if it was ever set, otherwise `key` (plugged in, and a desktop's only one).
    [[nodiscard]] static std::string setting(const std::string& key, const std::string& fallback) noexcept;
    // Set it for `which` (shared::PowerSource; Both sets each).
    static void setSetting(const std::string& key, uint32_t which, const std::string& value) noexcept;
    // Each of them: {plugged in, on battery}.
    [[nodiscard]] static std::pair<std::string, std::string> settings(const std::string& key, const std::string& fallback) noexcept;
    // (power_settings.cc) On battery or not, as the poll found it; before the first, asked
    // of the reader (none in a test without the power service: plugged in).
    static void knownOnBattery(bool on_battery) noexcept;
    static void setBatteryReader(bool (*reader)() noexcept) noexcept;
private:
    static std::atomic<uint32_t>  last_on_ac_;  // 0xFF = uninitialised
};

} // namespace fbx::xserver
