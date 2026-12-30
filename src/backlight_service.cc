#include "xserver/aside.h"
#include "xserver/backlight_service.h"
#include "xserver/config_service.h"
#include "xserver/ipc_socket.h"
#include <chrono>
#include <sys/types.h>
#include <sys/backlight.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <iostream>
#include <string>

namespace fbx::xserver {

std::atomic<uint32_t> BacklightService::current_level_{0xFFu}; // uninitialised

namespace {
std::atomic<bool> g_none{false};     // no screen of ours can be made brighter
std::atomic<bool> g_silent{false};   // setSilent(): a pretend backlight

std::atomic<uint32_t> g_saved{0};    // the level idle began at; 0 while not idle

constexpr uint32_t kNone = 0xFFu;
std::atomic<uint32_t> g_before{kNone};   // the level before dimForNow(); kNone while it isn't

constexpr const char* kLevelKey = "backlight.level";   // plugged in (and a desktop)
constexpr const char* kBatteryLevelKey = "backlight.level.battery";
std::atomic<bool> g_on_battery{false};
const char* levelKey() noexcept { return g_on_battery ? kBatteryLevelKey : kLevelKey; }
constexpr uint32_t kLowestAtStart = 5;   // a login screen nobody can see helps nobody

// The screen's backlight(9) device (group `video`, which the compositor is in for DRM:
// no root needed), asked directly: running backlight(8) for it held the desktop up at
// each press of a brightness key. Not the keyboard's light. -1 if there's none.
int openPanel() noexcept {
    for (int i = 0; i < 8; ++i) {
        const std::string path = "/dev/backlight/backlight" + std::to_string(i);
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        backlight_info info{};
        if (::ioctl(fd, BACKLIGHTGETINFO, &info) != 0 || info.type != BACKLIGHT_TYPE_KEYBOARD) return fd;
        ::close(fd);
    }
    return -1;
}

// ACPI video is for machines that only have that.
int readDevice() noexcept {
    if (const int fd = openPanel(); fd >= 0) {
        backlight_props p{};
        const bool ok = ::ioctl(fd, BACKLIGHTGETSTATUS, &p) == 0;
        ::close(fd);
        if (ok) return static_cast<int>(std::min<uint32_t>(p.brightness, 100u));
    }
    int brightness = 0;
    size_t len = sizeof(brightness);
    if (sysctlbyname("hw.acpi.video.lcd0.brightness", &brightness, &len, nullptr, 0) == 0)
        return std::clamp(brightness, 0, 100);
    return -1;
}

bool writeDevice(uint32_t level) noexcept {
    if (const int fd = openPanel(); fd >= 0) {
        backlight_props p{};
        bool ok = ::ioctl(fd, BACKLIGHTGETSTATUS, &p) == 0;
        p.brightness = level;
        ok = ok && ::ioctl(fd, BACKLIGHTUPDATESTATUS, &p) == 0;
        ::close(fd);
        if (ok) return true;
    }
    int val = static_cast<int>(level);
    return sysctlbyname("hw.acpi.video.lcd0.brightness", nullptr, nullptr, &val, sizeof(val)) == 0;
}

BacklightService::Device g_device{readDevice, writeDevice};
}  // namespace

void BacklightService::setDevice(Device d) noexcept { g_device = d; }

// ── The level ────────────────────────────────────────────────────────────────

uint32_t BacklightService::getLevel() noexcept {
    if (g_silent) return current_level_;
    if (const int b = g_device.read(); b >= 0) current_level_ = static_cast<uint32_t>(b);
    else if (current_level_ == 0xFFu) { g_none = true; current_level_ = 80; }   // no backlight: say 80%
    return current_level_;
}

void BacklightService::writeLevel(uint32_t level) noexcept {
    level = std::min(level, 100u);
    current_level_ = level;
    if (g_silent) return;
    if (g_device.write(level)) std::cout << "[BacklightService] Brightness set to " << level << "%\n";
    else std::cerr << "[BacklightService] no backlight device or ACPI video — not applied\n";
}

namespace {
// The level chosen for this (plugged in, or on battery); kNone if it never was.
uint32_t keptLevel() noexcept {
    const std::string kept = ConfigService::get(levelKey());
    uint32_t level = 0;
    const auto [end, err] = std::from_chars(kept.data(), kept.data() + kept.size(), level);
    if (kept.empty() || err != std::errc{} || end != kept.data() + kept.size()) return kNone;
    return std::clamp(level, kLowestAtStart, 100u);
}
// Dimmed or dark (idle): where it comes back to. True if it was.
bool afterIdle(uint32_t level) noexcept {
    for (uint32_t was = g_saved; was;) if (g_saved.compare_exchange_weak(was, std::max(1u, level))) return true;
    return false;
}
}  // namespace

void BacklightService::dimForNow(uint32_t level) noexcept {
    const uint32_t now = g_saved ? g_saved.load() : getLevel();
    if (g_none || now <= level) return;
    uint32_t none = kNone;
    (void)g_before.compare_exchange_strong(none, now);
    if (!afterIdle(level)) writeLevel(level);
}

void BacklightService::putBack() noexcept {
    const uint32_t before = g_before.exchange(kNone);
    if (before == kNone) return;                   // (it wasn't dimmed, or was set by hand since)
    const uint32_t kept = keptLevel(), level = kept == kNone ? before : kept;
    if (!afterIdle(level)) writeLevel(level);
}

// The user's choice, kept for the next start: the firmware begins each at its own.
// (Idle dimming isn't one: it uses writeLevel.)
void BacklightService::setLevel(uint32_t level) noexcept {
    level = std::min(level, 100u);
    g_before = kNone;
    (void)afterIdle(level);
    writeLevel(level);
    const std::string kept = std::to_string(level);
    if (ConfigService::get(levelKey()) != kept) ConfigService::set(levelKey(), kept);
}

void BacklightService::powerSourceChanged(bool on_battery) noexcept {
    if (g_on_battery.exchange(on_battery) == on_battery) return;
    if (g_none) return;
    const uint32_t level = keptLevel(), before = g_before;
    if (level == kNone) {
        // Never set for this: as it is now, from here on. (Without Battery Saver, that is.)
        const uint32_t now = before != kNone ? before : g_saved ? g_saved.load() : getLevel();
        if (now <= 100) ConfigService::set(levelKey(), std::to_string(now));
        return;
    }
    if (before != kNone) return;                   // (putBack() sets it)
    std::cout << "[BacklightService] " << (on_battery ? "On battery" : "Plugged in") << ": brightness " << level << "%\n";
    if (!afterIdle(level)) writeLevel(level);
}

void BacklightService::init() noexcept {
    const std::string kept = ConfigService::get(kLevelKey);
    uint32_t level = 0;
    const auto [end, err] = std::from_chars(kept.data(), kept.data() + kept.size(), level);
    if (kept.empty() || err != std::errc{} || end != kept.data() + kept.size()) return;   // never set here: left as it is
    if (!g_silent && g_device.read() < 0) return;
    writeLevel(std::clamp(level, kLowestAtStart, 100u));
}

// ── Idle dimming ─────────────────────────────────────────────────────────────

namespace {
std::mutex g_idle_mutex;
std::condition_variable g_idle_cv;
BacklightService::Idle g_idle_wanted = BacklightService::Idle::Active;
bool g_idle_changed = false;
std::atomic<int> g_has_device{-1};   // -1 not looked yet
constexpr uint32_t kDimPercent = 30;  // of the level it was at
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
        aside([] {
            // Whether there's a backlight at all.
            if (!g_silent) g_has_device = g_device.read() >= 0 ? 1 : 0;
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
                    if (const uint32_t back = g_saved.exchange(0)) writeLevel(back);   // (unless shutdown did already)
                }
                else if (want == Idle::Dim) writeLevel(std::max(1u, saved * kDimPercent / 100));
                else writeLevel(0);
                applied = want;
            }
        });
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
    const uint32_t before_idle = g_saved;   // (a key pressed while it's dimmed: from where it was)
    const int next = static_cast<int>(before_idle ? before_idle : getLevel()) + delta;
    setLevel(static_cast<uint32_t>(std::clamp(next, 0, 100)));
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

void BacklightService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                      const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<BacklightOpcode>(msg.opcode_)) {

    case BacklightOpcode::GetBrightness: {
        BacklightState st{};
        // The shell asks every second: what we know will do, but for a look now and then.
        static auto looked = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (current_level_ == 0xFFu || now - looked > std::chrono::seconds(30)) {
            (void)getLevel();
            looked = now;
        }
        st.level_ = current_level_;
        st.none_ = g_none ? 1u : 0u;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case BacklightOpcode::SetBrightness: {
        BacklightState req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (req.how_long_ == static_cast<uint32_t>(HowLong::Back)) putBack();
        else if (req.how_long_ == static_cast<uint32_t>(HowLong::ForNow)) dimForNow(std::min(req.level_, 100u));
        else setLevel(req.level_);
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        BacklightState st{};
        st.level_ = current_level_;
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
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
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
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
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[BacklightService] Unknown opcode: 0x"
                  << std::hex << msg.opcode_ << "\n";
        break;
    }
}

} // namespace fbx::xserver
