#include "xserver/backlight_service.h"
#include "xserver/backlight.h"
#include "xserver/async_shell.h"
#include "xserver/ipc_socket.h"
#include <chrono>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <iostream>
#include <string>

namespace fbx::xserver {

std::atomic<uint32_t> BacklightService::current_level_{0xFFu}; // uninitialised

namespace {
std::atomic<bool> g_silent{false};   // setSilent(): a pretend backlight
}

// ── Sysctl helpers ───────────────────────────────────────────────────────────

uint32_t BacklightService::getLevel() noexcept {
    if (g_silent) return current_level_;
    // Prefer the backlight(8) device (/dev/backlight0 is group `video`, which the
    // compositor is already in for DRM — no root needed). Fall back to the ACPI
    // video sysctl on machines that only expose that.
    int b = backlight::parseBrightness(spawnArgvCapture({"backlight"}));
    if (b >= 0) { current_level_ = static_cast<uint32_t>(b); return current_level_; }

    int brightness = 80; // safe fallback
    size_t len = sizeof(brightness);
    if (sysctlbyname("hw.acpi.video.lcd0.brightness", &brightness, &len,
                     nullptr, 0) == 0) {
        current_level_ = static_cast<uint32_t>(std::clamp(brightness, 0, 100));
    } else if (current_level_ == 0xFFu) {
        current_level_ = 80; // no backlight device or ACPI video — assume 80%
    }
    return current_level_;
}

void BacklightService::writeLevel(uint32_t level) noexcept {
    level = std::min(level, 100u);
    current_level_ = level;
    if (g_silent) return;
    // backlight(8) device first (video group, no root); argv, no shell. ACPI
    // sysctl fallback.
    if (spawnArgvRun({"backlight", std::to_string(level)}) == 0) {
        std::cout << "[BacklightService] Brightness set to " << level << "% (backlight device)\n";
        return;
    }
    int val = static_cast<int>(level);
    if (sysctlbyname("hw.acpi.video.lcd0.brightness", nullptr, nullptr,
                     &val, sizeof(val)) == 0) {
        std::cout << "[BacklightService] Brightness set to " << level << "% (ACPI)\n";
    } else {
        std::cerr << "[BacklightService] no backlight device or ACPI video — not applied\n";
    }
}

// ── Idle dimming ─────────────────────────────────────────────────────────────

namespace {
std::mutex g_idle_mutex;
std::condition_variable g_idle_cv;
BacklightService::Idle g_idle_wanted = BacklightService::Idle::Active;
bool g_idle_changed = false;
std::atomic<int> g_has_device{-1};   // -1 not looked yet
constexpr uint32_t kDimPercent = 30;  // of the level it was at
std::atomic<uint32_t> g_saved{0};     // the level idle began at; 0 while not idle
}  // namespace

void BacklightService::leaveIdleNow() noexcept {
    if (const uint32_t saved = g_saved.exchange(0)) writeLevel(saved);
}

bool BacklightService::hasDevice() noexcept { return g_has_device.load() == 1; }

void BacklightService::setSilent() noexcept {
    g_silent = true;
    current_level_ = 80;
    g_has_device = 1;   // (the pretend one: dimmed by it, not by the picture)
}

void BacklightService::setIdle(Idle phase) noexcept {
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread([] {
            // Whether there's a backlight at all: backlight(8) answers, or ACPI video.
            if (!g_silent) {
                int b = backlight::parseBrightness(spawnArgvCapture({"backlight"}));
                int acpi = 0;
                size_t len = sizeof(acpi);
                g_has_device = (b >= 0 || sysctlbyname("hw.acpi.video.lcd0.brightness", &acpi, &len, nullptr, 0) == 0) ? 1 : 0;
            }
            Idle applied = Idle::Active;
            uint32_t saved = 0;
            for (;;) {
                Idle want;
                {
                    std::unique_lock<std::mutex> lk(g_idle_mutex);
                    g_idle_cv.wait(lk, [] { return g_idle_changed; });
                    g_idle_changed = false;
                    want = g_idle_wanted;
                }
                if (want == applied || g_has_device.load() != 1) {
                    applied = want;
                    continue;
                }
                if (applied == Idle::Active) {
                    saved = std::max(1u, getLevel());   // where to come back to
                    g_saved = saved;
                }
                if (want == Idle::Active) {
                    if (g_saved.exchange(0)) writeLevel(saved);   // (unless shutdown did already)
                }
                else if (want == Idle::Dim) writeLevel(std::max(1u, saved * kDimPercent / 100));
                else writeLevel(0);
                applied = want;
            }
        }).detach();
    });
    {
        std::lock_guard<std::mutex> lk(g_idle_mutex);
        g_idle_wanted = phase;
        g_idle_changed = true;
    }
    g_idle_cv.notify_one();
}

// ── step() — called directly from key handler in main.cc ─────────────────────

void BacklightService::step(int delta) noexcept {
    uint32_t cur = getLevel();
    int next = static_cast<int>(cur) + delta;
    writeLevel(static_cast<uint32_t>(std::clamp(next, 0, 100)));
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

void BacklightService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                      const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<BacklightOpcode>(msg.opcode_)) {

    case BacklightOpcode::GetBrightness: {
        BacklightState st{};
        // The shell asks every second, and asking the device is a process run while the
        // desktop waits: what we know will do, but for a look now and then.
        static auto looked = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (current_level_ == 0xFFu || now - looked > std::chrono::seconds(30)) {
            (void)getLevel();
            looked = now;
        }
        st.level_ = current_level_;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BacklightOpcode::SetBrightness: {
        BacklightState req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        writeLevel(req.level_);
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        BacklightState st{};
        st.level_ = current_level_;
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BacklightOpcode::StepUp: {
        BacklightStepRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t s = (req.step_ > 0 && req.step_ <= 100) ? req.step_ : 10u;
        step(static_cast<int>(s));
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        BacklightState st{};
        st.level_ = current_level_;
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BacklightOpcode::StepDown: {
        BacklightStepRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t s = (req.step_ > 0 && req.step_ <= 100) ? req.step_ : 10u;
        step(-static_cast<int>(s));
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        BacklightState st{};
        st.level_ = current_level_;
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[BacklightService] Unknown opcode: 0x"
                  << std::hex << msg.opcode_ << "\n";
        break;
    }
}

} // namespace fbx::xserver
