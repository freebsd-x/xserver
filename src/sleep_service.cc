#include "xserver/sleep_service.h"
#include "shared/event_log.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace fbx::xserver {

namespace {
std::mutex g_mutex;
SleepService::Hooks g_hooks;
std::atomic<bool> g_busy{false};
std::thread g_worker;
std::atomic<long long> g_slept_at{0};   // wall-clock seconds; 0: no sleep asked for

void goToSleep(std::string reason, SleepService::Hooks h) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    const bool greeter = h.at_greeter && h.at_greeter();
    const uint64_t before = h.secure_frames ? h.secure_frames() : 0;
    // What's on screen already shows nothing (dark, or locked): waking shows
    // that, and a dark screen isn't drawn again anyway.
    const bool already = h.secure_now && h.secure_now();
    if (!greeter && h.lock) h.lock();
    if (h.redraw) h.redraw();

    // Else a frame shown locked or dark since the lock. The greeter shows
    // no desktop.
    auto safe = [&] {
        return greeter || already || !h.secure_frames || h.secure_frames() > before;
    };
    bool shown = safe();
    while (!shown && Clock::now() - t0 < std::chrono::milliseconds(h.wait_ms)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (h.redraw) h.redraw();
        shown = safe();
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    if (shown)
        std::cout << "[Sleep] " << reason << ": " << (greeter ? "at the greeter" : "locked screen shown")
                  << " after " << ms << " ms; suspending\n";
    else
        std::cout << "[Sleep] " << reason << ": no locked frame shown in " << ms
                  << " ms; suspending anyway\n";
    // The flip was asked for; give it the frame or two it takes to be seen.
    if (shown && !greeter) std::this_thread::sleep_for(std::chrono::milliseconds(50));

    fbx::event::info("Going to sleep (" + reason + ")");
    g_slept_at = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int r = h.suspend ? h.suspend() : -1;
    if (r != 0) {
        g_slept_at = 0;
        std::cout << "[Sleep] " << reason << ": suspend refused (" << r << ")\n";
        fbx::event::warn("Sleep refused (" + std::to_string(r) + "): still awake");
    }
    g_busy = false;
}
}  // namespace

long SleepService::takeWake() noexcept {
    const long long at = g_slept_at.exchange(0);
    if (at == 0) return -1;
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return static_cast<long>(now > at ? now - at : 0);
}

void SleepService::init(Hooks hooks) noexcept {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_hooks = std::move(hooks);
}

bool SleepService::now(const char* reason) noexcept {
    if (g_busy.exchange(true)) return false;
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_worker.joinable()) g_worker.join();   // the last one is done (g_busy was clear)
    try {
        g_worker = std::thread(goToSleep, std::string(reason ? reason : "?"), g_hooks);
    } catch (...) {
        g_busy = false;
        return false;
    }
    return true;
}

void SleepService::join() noexcept {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_worker.joinable()) g_worker.join();
}

}  // namespace fbx::xserver
