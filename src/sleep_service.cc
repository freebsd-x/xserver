#include "xserver/sleep_service.h"
#include "xserver/sleep_check.h"
#include "shared/event_log.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>

namespace fbx::xserver {

namespace {
std::mutex g_mutex;
SleepService::Hooks g_hooks;
std::atomic<bool> g_busy{false};
std::thread g_worker;
// The last suspend asked for: when (both clocks), and the kernel's messages then.
struct Asked {
    bool pending = false;
    int64_t wall_ms = 0, mono_ms = 0;
    std::string log_tail;
    bool check = true;
};
std::mutex g_asked_mutex;
Asked g_asked;

std::pair<int64_t, int64_t> realClocks() {
    using namespace std::chrono;
    return {duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(),
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()};
}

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
    {
        Asked a;
        a.pending = true;
        std::tie(a.wall_ms, a.mono_ms) = h.clocks ? h.clocks() : realClocks();
        a.check = !h.real || h.real();
        if (a.check) a.log_tail = sleepcheck::tail(h.kernel_log ? h.kernel_log() : sleepcheck::kernelLog());
        std::lock_guard<std::mutex> lk(g_asked_mutex);
        g_asked = std::move(a);
    }
    const int r = h.suspend ? h.suspend() : -1;
    if (r != 0) {
        {
            std::lock_guard<std::mutex> lk(g_asked_mutex);
            g_asked = {};
        }
        std::cout << "[Sleep] " << reason << ": suspend refused (" << r << ")\n";
        fbx::event::warn("Sleep refused (" + std::to_string(r) + "): still awake");
    }
    g_busy = false;
}
}  // namespace

std::optional<SleepService::Wake> SleepService::takeWake() noexcept {
    Asked a;
    {
        std::lock_guard<std::mutex> lk(g_asked_mutex);
        if (!g_asked.pending) return std::nullopt;
        a = std::move(g_asked);
        g_asked = {};
    }
    Hooks h;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        h = g_hooks;
    }
    const auto [wall, mono] = h.clocks ? h.clocks() : realClocks();
    Wake w;
    w.seconds = static_cast<long>(wall > a.wall_ms ? (wall - a.wall_ms) / 1000 : 0);
    w.asleep = static_cast<long>(sleepcheck::asleepMs(wall - a.wall_ms, mono - a.mono_ms) / 1000);
    if (a.check && !sleepcheck::slept(wall - a.wall_ms, mono - a.mono_ms)) {
        w.slept = false;
        w.asleep = 0;
        try {
            w.why = sleepcheck::refusal(a.log_tail, h.kernel_log ? h.kernel_log() : sleepcheck::kernelLog());
        } catch (...) {}
    }
    if (!a.check) w.asleep = w.seconds;   // (a fake sleep: as long as it was asked for)
    return w;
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
