#pragma once
// The battery, as the desktop shows it and acts on it: its state from FreeBSD's,
// the time left or to full, and what's done when it's nearly empty. Kept apart
// from the service so it can be tested without a battery.

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace fbx::xserver::battery {

// hw.acpi.battery.state is a set of bits (acpiio.h): 1 discharging, 2 charging,
// 4 critical; all three (7): no battery. (It was read as a number: "4" taken for
// charging, so a critical battery showed as charging and charging never did.)
inline constexpr int kDischarging = 1, kCharging = 2, kCritical = 4, kAbsent = 7;

// The protocol's battery_state_: 0 discharging, 1 charging, 2 full (or plugged in
// and not charging: the laptop holding it below full), 3 absent.
inline uint32_t protocolState(int bits, bool on_ac) {
    if (bits == kAbsent) return 3;
    if (bits & kCharging) return 1;
    if (on_ac) return 2;
    return 0;
}

inline bool critical(int bits) { return bits != kAbsent && (bits & kCritical) != 0; }

inline constexpr uint32_t kUnknown = 0xFFFFFFFFu;
inline constexpr uint32_t kAcpiUnknown = 0xFFFFFFFFu;   // ACPI_BATT_UNKNOWN

// Minutes until empty, from the remaining capacity and the rate it's used at (the
// same unit, mWh and mW or mAh and mA); unknown with no rate.
inline uint32_t minutesLeft(uint32_t remaining, uint32_t rate) {
    if (rate == 0 || rate == kAcpiUnknown || remaining == kAcpiUnknown) return kUnknown;
    return static_cast<uint32_t>(static_cast<uint64_t>(remaining) * 60 / rate);
}

// Minutes until full while charging.
inline uint32_t minutesToFull(uint32_t remaining, uint32_t full, uint32_t rate) {
    if (rate == 0 || rate == kAcpiUnknown || remaining == kAcpiUnknown || full == kAcpiUnknown || full == 0)
        return kUnknown;
    if (remaining >= full) return 0;
    return static_cast<uint32_t>(static_cast<uint64_t>(full - remaining) * 60 / rate);
}

// Nearly empty, on battery: the desktop says so, then locks and sleeps before the
// battery runs out (a sleeping laptop lasts days on what's left; one that dies loses
// what was open). Plugging it in in the meantime is enough.
inline constexpr int kCriticalPercent = 5;
inline constexpr auto kCriticalGrace = std::chrono::seconds(60);

class CriticalWatch {
public:
    using Clock = std::chrono::steady_clock;
    enum class Do { Nothing, Warn, Sleep };

    // Each reading (every half minute, or so).
    Do step(bool on_battery, int percent, bool critical_bit, Clock::time_point now,
            std::chrono::seconds grace = kCriticalGrace) {
        const bool nearly_empty = on_battery && (percent <= kCriticalPercent || critical_bit);
        if (!nearly_empty) {
            since_.reset();
            return Do::Nothing;
        }
        if (!since_) {
            since_ = now;
            return Do::Warn;
        }
        if (now - *since_ >= grace) {
            since_ = now;   // (once more after the next grace, if it's woken and still empty)
            return Do::Sleep;
        }
        return Do::Nothing;
    }

private:
    std::optional<Clock::time_point> since_;
};

// Whether devd's news is about the charger: "!system=ACPI subsystem=ACAD type=\_SB_.AC0
// notify=0x01", plugged in (0x00 pulled out). One message may hold several lines.
[[nodiscard]] inline bool chargerNews(std::string_view devd) noexcept {
    for (size_t at = 0; at < devd.size();) {
        size_t end = devd.find('\n', at);
        if (end == devd.npos) end = devd.size();
        const std::string_view line = devd.substr(at, end - at);
        const std::string_view body = line.substr(line.starts_with('!') ? 1 : line.size());   // (a notice: "!", others not)
        if ((body.starts_with("system=ACPI ") || body.find(" system=ACPI ") != body.npos) &&
            (body.find(" subsystem=ACAD ") != body.npos || body.ends_with(" subsystem=ACAD"))) return true;
        at = end + 1;
    }
    return false;
}

}  // namespace fbx::xserver::battery
