#pragma once

// Whether a suspend really happened, and if not, what the kernel said.
//
// acpiconf -s 3 returns before the suspend starts, and when a driver refuses
// (DEVICE_SUSPEND fails) the kernel backs out and says "resumed" all the
// same: no program is told. Two things tell:
//
//  - FreeBSD's monotonic clock stops while asleep and the wall clock is set
//    again on waking, so time asleep is the wall clock's lead over the
//    monotonic one. Not asleep: no lead.
//  - The kernel's message buffer (kern.msgbuf, readable by anyone here)
//    names the driver that refused, and often why ("drmn0: suspend: ...").

#include <cstdint>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/sysctl.h>

namespace fbx::xserver::sleepcheck {

// Asleep at all: the wall clock ran at least a second ahead of the monotonic one.
inline constexpr int64_t kMinAsleepMs = 1000;

inline int64_t asleepMs(int64_t wall_ms, int64_t mono_ms) noexcept {
    const int64_t d = wall_ms - mono_ms;
    return d > 0 ? d : 0;
}
inline bool slept(int64_t wall_ms, int64_t mono_ms) noexcept {
    return asleepMs(wall_ms, mono_ms) >= kMinAsleepMs;
}

// The end of the kernel's messages before the suspend was asked for, to find
// where the new ones start.
inline std::string tail(std::string_view log, std::size_t n = 160) {
    return std::string(log.size() > n ? log.substr(log.size() - n) : log);
}

namespace detail {
inline std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.remove_suffix(1);
    // A syslog priority, if the buffer kept one: "<6>".
    if (s.size() > 2 && s.front() == '<') {
        const auto close = s.find('>');
        if (close != std::string_view::npos && close <= 3) s.remove_prefix(close + 1);
    }
    return s;
}
}  // namespace detail

// What refused the suspend, from the kernel's messages since `before` (the
// tail taken when it was asked for; empty, or not found: all of them).
// "" when they show no refusal.
//   "drmn0: suspend: the link is not ours to start (x)" -> "drmn0: the link is not ours to start (x)"
//   only "DEVICE_SUSPEND(drmn0) failed: 45"            -> "drmn0 refused (error 45)"
inline std::string refusal(std::string_view before, std::string_view log) {
    if (!before.empty()) {
        const auto at = log.rfind(before);
        if (at != std::string_view::npos) log.remove_prefix(at + before.size());
    }
    // The last refusal, if more than one: what came before it was another try.
    const auto failed = log.rfind("device_suspend failed");
    if (failed == std::string_view::npos) return {};
    std::string_view upto = log.substr(0, failed);
    const auto prev = upto.rfind("device_suspend failed");   // (an older try's end)
    if (prev != std::string_view::npos) upto.remove_prefix(prev + 21);

    std::string said, first_dev, first_err;
    std::size_t pos = 0;
    while (pos <= upto.size()) {
        auto nl = upto.find('\n', pos);
        if (nl == std::string_view::npos) nl = upto.size();
        const auto line = detail::trim(upto.substr(pos, nl - pos));
        pos = nl + 1;
        if (const auto s = line.find(": suspend: "); s != std::string_view::npos && s > 0 &&
            line.substr(0, s).find(' ') == std::string_view::npos) {
            said = std::string(line.substr(0, s)) + ": " + std::string(line.substr(s + 11));
        } else if (first_dev.empty() && line.starts_with("DEVICE_SUSPEND(")) {
            const auto close = line.find(')');
            const auto colon = line.rfind(": ");
            if (close != std::string_view::npos) {
                first_dev = std::string(line.substr(15, close - 15));
                if (colon != std::string_view::npos && colon > close) first_err = std::string(line.substr(colon + 2));
            }
        }
    }
    if (!said.empty()) return said;
    if (!first_dev.empty())
        return first_dev + " refused" + (first_err.empty() ? std::string() : " (error " + first_err + ")");
    return "a device refused";
}

// The kernel's message buffer; "" if it can't be read.
inline std::string kernelLog() {
    std::size_t len = 0;
    if (::sysctlbyname("kern.msgbuf", nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::string buf(len + 4096, '\0');   // (it may grow between the two calls)
    len = buf.size();
    if (::sysctlbyname("kern.msgbuf", buf.data(), &len, nullptr, 0) != 0) return {};
    buf.resize(len);
    while (!buf.empty() && buf.back() == '\0') buf.pop_back();
    return buf;
}

}  // namespace fbx::xserver::sleepcheck
