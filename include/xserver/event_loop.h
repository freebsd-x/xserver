#pragma once

#include "xserver/unique_fd.h"
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <atomic>
#include <functional>
#include <unordered_map>
#include <memory>
#include <expected>
#include <system_error>

namespace fbx::xserver {

class EventLoop {
public:
    using Callback = std::function<void()>;

    static std::expected<std::unique_ptr<EventLoop>, std::error_code> create() noexcept;

    EventLoop() noexcept;
    ~EventLoop() noexcept;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    std::expected<void, std::error_code> addFd(int fd, Callback callback) noexcept;
    void removeFd(int fd) noexcept;

    std::expected<void, std::error_code> addTimer(int id, int interval_ms, Callback callback) noexcept;
    // Start every timer again. FreeBSD loses a periodic kqueue timer that comes due
    // while suspend has every process stopped (stop_all_proc): resume_all_proc never
    // calls kqtimer_proc_continue, so it never fires again. Adding it once more
    // re-arms it. How many timers it re-armed.
    int rearmTimers() noexcept;
    // A timer there is, from now on this often (nothing happens if it's so already, or if
    // there's no such timer).
    void setInterval(int id, int interval_ms) noexcept;

    void run() noexcept;
    // For good, and from a signal handler too: one that comes before run(), or as it goes
    // to sleep, isn't lost (it sets a flag and wakes the kqueue).
    void stop() noexcept;

private:
    UniqueFd kq_;
    std::unordered_map<int, Callback> callbacks_;
    std::unordered_map<int, Callback> timer_callbacks_;
    std::unordered_map<int, int> timer_intervals_;   // ms, by timer id
    std::atomic<bool> stopped_{false};
};

} // namespace fbx::xserver
