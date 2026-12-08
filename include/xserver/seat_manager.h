#pragma once

// Where seat devices (DRM, evdev) come from. The compositor gets them from
// xsessiond (XsessiondDeviceManager — the root daemon opens them, owns the VT,
// and handles switching; no seatd). Tools that only probe the hardware while
// the desktop is down use DirectSeat (xserver/direct_seat.h).

#include "xserver/unique_fd.h"
#include <expected>
#include <string>
#include <system_error>

namespace fbx::xserver {

struct SeatDevice {
    UniqueFd fd_;
    int device_id_;
};

class ISeatManager {
public:
    virtual ~ISeatManager() noexcept = default;

    virtual std::expected<SeatDevice, std::error_code> openDevice(const std::string& path) noexcept = 0;
    // Closes the device's fd too: callers release their UniqueFd first.
    virtual std::expected<void, std::error_code> closeDevice(int device_id) noexcept = 0;
    [[nodiscard]] virtual int getFd() const noexcept = 0;
    virtual std::expected<void, std::error_code> dispatch(int timeout_ms = 0) noexcept = 0;

    // Enter shutdown: later closeDevice() calls may be skipped so teardown
    // can't block on the seat. Default no-op.
    virtual void beginShutdown() noexcept {}
};

} // namespace fbx::xserver
