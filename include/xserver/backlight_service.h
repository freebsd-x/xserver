#pragma once

#include <atomic>

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Backlight — the screen's backlight(9) device, or ACPI video.
// The level the user chose is kept, and set again by init() at the next start.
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
    // back to where it was (active). On a worker thread, which applies
    // the latest asked for; the level it comes back to is read as idle begins, or set
    // since. hasDevice(): whether there's a backlight to turn (a
    // desktop monitor has none: dimming is then done to the picture instead); known
    // once the worker has looked, false till then.
    enum class Idle { Active, Dim, Off };
    static void setIdle(Idle phase) noexcept;
    // A headless run's: the machine's backlight is not its own. A pretend one
    // instead, in memory (80% to begin with): keys, clients and idle dimming
    // all work on it, and nothing reaches the device or ACPI. Before anything
    // else here.
    static void setSilent() noexcept;
    // Set it (0-100), as a client's SetBrightness does, and remember it.
    static void setLevel(uint32_t level) noexcept;
    // Battery Saver's: no brighter than this until it's put back. Not kept.
    static void dimForNow(uint32_t level) noexcept;
    static void putBack() noexcept;
    // As it was left last time; untouched if it was never set here. Never quite dark.
    static void init() noexcept;
    // Plugged in or unplugged: the brightness last set for that (kept for each, as Settings
    // and the keys set it); the first time, the one there is now is kept for it.
    static void powerSourceChanged(bool on_battery) noexcept;
    // The machine's own, unless a test puts another here. read(): -1 without one.
    struct Device { int (*read)() noexcept; bool (*write)(uint32_t level) noexcept; };
    static void setDevice(Device d) noexcept;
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
