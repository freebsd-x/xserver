#pragma once

// DirectSeat: open seat devices directly, for the diagnostic tools
// (freebsdx-diag, freebsdx-audit). Works for a user in the video group while
// the desktop is down — DRM gives master to the first opener. Never used by
// the compositor, which gets its devices from xsessiond. Header-only.

#include "xserver/seat_manager.h"

#include <cerrno>
#include <fcntl.h>
#include <map>
#include <unistd.h>

namespace fbx::xserver {

class DirectSeat final : public ISeatManager {
public:
    std::expected<SeatDevice, std::error_code> openDevice(const std::string& path) noexcept override {
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return std::unexpected(std::error_code(errno, std::generic_category()));
        const int id = next_id_++;
        fds_[id] = fd;
        return SeatDevice{ .fd_ = UniqueFd(fd), .device_id_ = id };
    }

    std::expected<void, std::error_code> closeDevice(int device_id) noexcept override {
        auto it = fds_.find(device_id);
        if (it == fds_.end()) return std::unexpected(std::make_error_code(std::errc::no_such_device));
        ::close(it->second);
        fds_.erase(it);
        return {};
    }

    [[nodiscard]] int getFd() const noexcept override { return -1; }
    std::expected<void, std::error_code> dispatch(int) noexcept override { return {}; }

private:
    // device id → fd. closeDevice() closes it (callers release their UniqueFd
    // first); a device never closed stays with its caller's UniqueFd.
    std::map<int, int> fds_;
    int next_id_ = 1;
};

} // namespace fbx::xserver
