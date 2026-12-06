#pragma once

#include <atomic>

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Backlight — reads/writes hw.acpi.video.lcd0.brightness.
// Also exposes a static step() entry point called directly by the
// input handler in main.cc when KEY_BRIGHTNESSUP / KEY_BRIGHTNESSDOWN
// are pressed, so no client socket is involved.
class BacklightService {
public:
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Called from main.cc key handler (no IPC round-trip).
    // delta > 0 → step up, delta < 0 → step down (clamped to [0,100]).
    static void step(int delta) noexcept;

    static uint32_t getLevel() noexcept;

    // Idle: the backlight down to a fraction of where it was (dim), off (dark), or
    // back to where it was (active). On a worker thread — each change runs
    // backlight(8) — which applies the latest asked for; the level it comes back to
    // is read as idle begins. hasDevice(): whether there's a backlight to turn (a
    // desktop monitor has none: dimming is then done to the picture instead); known
    // once the worker has looked, false till then.
    enum class Idle { Active, Dim, Off };
    static void setIdle(Idle phase) noexcept;
    [[nodiscard]] static bool hasDevice() noexcept;
    // Back to the level idle began at, now, on this thread (shutting down: the console
    // mustn't be left dark).
    static void leaveIdleNow() noexcept;

private:
    static void writeLevel(uint32_t level) noexcept;

    // Cached level; 0xFF = uninitialised (read from sysctl on first use).
    static std::atomic<uint32_t> current_level_;   // (the idle worker writes it too)
};

} // namespace fbx::xserver
