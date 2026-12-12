#pragma once

#include "xserver/unique_fd.h"
#include <condition_variable>
#include <cstdint>
#include <fcntl.h>
#include <functional>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace fbx::xserver {

// Waits for something on a thread of its own, so that the event loop needn't: after
// each begin(), `wait` is called there, and then fd() is readable until taken().
class FrameWaiter {
public:
    explicit FrameWaiter(std::function<void()> wait) : wait_(std::move(wait)) {
        int ends[2];
        if (::pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0) return;
        read_.reset(ends[0]);
        write_.reset(ends[1]);
        thread_ = std::thread([this] { run(); });
    }
    ~FrameWaiter() {
        if (!thread_.joinable()) return;
        {
            const std::lock_guard lock(mutex_);
            over_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    FrameWaiter(const FrameWaiter&) = delete;
    FrameWaiter& operator=(const FrameWaiter&) = delete;

    [[nodiscard]] int fd() const noexcept { return read_.get(); }

    void begin() {
        {
            const std::lock_guard lock(mutex_);
            asked_ = true;
        }
        wake_.notify_one();
    }

    // Is it over? (Once for each begin().)
    [[nodiscard]] bool taken() noexcept {
        uint8_t b;
        return ::read(read_.get(), &b, 1) == 1;
    }

private:
    void run() {
        for (;;) {
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] { return asked_ || over_; });
                if (over_) return;
                asked_ = false;
            }
            wait_();
            const uint8_t b = 1;
            (void)!::write(write_.get(), &b, 1);
        }
    }

    std::function<void()> wait_;
    UniqueFd read_, write_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool asked_{false}, over_{false};
    std::thread thread_;
};

} // namespace fbx::xserver
