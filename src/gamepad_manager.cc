#include "xserver/gamepad_manager.h"
#include "shared/logger.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>

#include <dev/evdev/input.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace fbx::xserver {

// ── Axis logical ID mapping ────────────────────────────────────────────────

int GamepadManager::absToLogical(int abs_code) noexcept {
    switch (abs_code) {
    case ABS_X:     return 0; // Left stick X
    case ABS_Y:     return 1; // Left stick Y
    case ABS_RX:    return 2; // Right stick X
    case ABS_RY:    return 3; // Right stick Y
    case ABS_Z:     return 4; // Left trigger
    case ABS_RZ:    return 5; // Right trigger
    case ABS_HAT0X: return 6; // D-pad X
    case ABS_HAT0Y: return 7; // D-pad Y
    default:        return -1; // unmapped
    }
}

// ── Which there are ────────────────────────────────────────────────────────

std::vector<int> GamepadManager::plugged() noexcept try {
    const auto has = [](int n, const char* what, unsigned bit) {
        char name[64];
        std::snprintf(name, sizeof(name), "kern.evdev.input.%d.%s", n, what);
        uint8_t bits[(KEY_MAX + 8) / 8 + 64] = {};
        size_t len = sizeof(bits);
        return ::sysctlbyname(name, bits, &len, nullptr, 0) == 0 && bit / 8 < len && ((bits[bit / 8] >> (bit % 8)) & 1);
    };
    std::vector<int> out;
    for (int n = 0; n < 64; ++n)
        if (has(n, "key_bits", BTN_GAMEPAD) && has(n, "type_bits", EV_ABS)) out.push_back(n);
    return out;
} catch (...) { return {}; }

std::vector<int> GamepadManager::look() noexcept try {
    std::vector<int> fresh;
    const auto there = hooks_.there();
    std::erase_if(refused_, [&](const auto& r) { return std::ranges::find(there, r.first) == there.end(); });
    for (const int n : there) {
        if (std::ranges::any_of(devices_, [n](const auto& d) { return d.second.n == n; })) continue;
        if (const auto r = refused_.find(n); r != refused_.end() && r->second-- > 0) continue;
        const int fd = hooks_.open(n);
        if (fd < 0) {                                    // (it may only just have come: again, and then less often)
            refused_[n] = refused_.contains(n) ? 15 : 0;
            continue;
        }
        refused_.erase(n);
        Dev dev;
        dev.n = n;
        while (std::ranges::any_of(devices_, [&](const auto& d) { return d.second.idx == dev.idx; })) ++dev.idx;
        for (const int ax : {ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y}) {
            struct input_absinfo info{};
            if (::ioctl(fd, EVIOCGABS(ax), &info) == 0 && info.maximum > info.minimum)
                dev.axes[ax] = {info.minimum, info.maximum, static_cast<uint32_t>(absToLogical(ax))};
        }
        char name[256] = "";
        (void)::ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        LOG_INFO("Game controller {}: {} (event{})", dev.idx, name, n);
        devices_.emplace(fd, std::move(dev));
        fresh.push_back(fd);
    }
    return fresh;
} catch (...) { return {}; }

std::vector<int> GamepadManager::fds() const {
    std::vector<int> out;
    for (const auto& [fd, d] : devices_) out.push_back(fd);
    return out;
}

// ── What they do ───────────────────────────────────────────────────────────

GamepadManager::Read GamepadManager::read(int fd) noexcept try {
    Read out;
    const auto it = devices_.find(fd);
    if (it == devices_.end()) return out;
    Dev& dev = it->second;
    for (;;) {
        struct input_event ev{};
        const ssize_t n = ::read(fd, &ev, sizeof(ev));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return out;
        if (n != static_cast<ssize_t>(sizeof(ev))) {     // unplugged (or taken back, as another console is shown)
            out.gone = true;
            return out;
        }
        if (ev.type == EV_KEY) {
            // The controller's own buttons, BTN_GAMEPAD to BTN_THUMBR; 2 is a key's repeat.
            if (ev.code < BTN_GAMEPAD || ev.code > BTN_GAMEPAD + 0x0F || ev.value == 2) continue;
            if (ev.value) dev.down.insert(ev.code);
            else dev.down.erase(ev.code);
            out.messages.push_back({.type_ = shared::InputEventType::GamepadButton, .value_a_ = ev.code, .value_b_ = ev.value, .modifiers_ = dev.idx, .char_value_ = 0});
        } else if (ev.type == EV_ABS) {
            const auto ax = dev.axes.find(ev.code);
            if (ax == dev.axes.end()) continue;
            const AxisInfo& ai = ax->second;
            // From its own range to -1000 to 1000; the triggers to 0 to 1000.
            const int64_t range = static_cast<int64_t>(ai.maximum) - ai.minimum;
            int32_t norm = static_cast<int32_t>((static_cast<int64_t>(ev.value) - ai.minimum) * 2000 / range - 1000);
            norm = std::clamp(norm, -1000, 1000);
            if (ai.logical_id == 4 || ai.logical_id == 5) norm = (norm + 1000) / 2;
            const auto id = static_cast<int32_t>(ai.logical_id);
            if (norm) dev.off[id] = norm;
            else dev.off.erase(id);
            out.messages.push_back({.type_ = shared::InputEventType::GamepadAxis, .value_a_ = id, .value_b_ = norm, .modifiers_ = dev.idx, .char_value_ = 0});
        }
    }
} catch (...) { return {}; }

std::vector<shared::InputMessage> GamepadManager::drop(int fd) noexcept try {
    const auto it = devices_.find(fd);
    if (it == devices_.end()) return {};
    const Dev dev = std::move(it->second);
    devices_.erase(it);
    LOG_INFO("Game controller {} is gone", dev.idx);
    hooks_.close(fd);
    std::vector<shared::InputMessage> out;               // (or the game runs on into the wall)
    for (const int32_t b : dev.down) out.push_back({.type_ = shared::InputEventType::GamepadButton, .value_a_ = b, .value_b_ = 0, .modifiers_ = dev.idx, .char_value_ = 0});
    for (const auto& [a, v] : dev.off) out.push_back({.type_ = shared::InputEventType::GamepadAxis, .value_a_ = a, .value_b_ = 0, .modifiers_ = dev.idx, .char_value_ = 0});
    return out;
} catch (...) { return {}; }

GamepadManager::~GamepadManager() noexcept {
    for (const auto& [fd, d] : devices_) hooks_.close(fd);
}

} // namespace fbx::xserver
