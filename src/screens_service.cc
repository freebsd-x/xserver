// SPDX-License-Identifier: MIT
#include "xserver/screens_service.h"
#include "shared/logger.h"
#include "xserver/config_service.h"
#include "xserver/xbus_reply.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>

namespace fbx::xserver {

namespace {

using namespace svc;
using Clock = std::chrono::steady_clock;
using O     = shared::ScreensOpcode;
using screens::Choice;
using screens::Show;

constexpr const char* kName        = "com.freebsdx.Screens";
constexpr const char* kLaptopScale = "display.scale_pct";    // (what it was called when there was one)

ScreensService::Hooks g_hw;
Choice                g_now;
uint64_t              g_monitor = 0;
std::optional<Choice> g_back;        // the choice before, while the new one isn't kept
Clock::time_point     g_until;

// The mode being tried (its words), and what it goes back to unless kept.
std::optional<std::string> g_mode_try;
std::string                g_mode_was;
Clock::time_point          g_mode_until;

std::function<void()> g_on_monitor;   // (onMonitor)

std::string key(const char* what, uint64_t monitor = g_monitor) { return std::format("display.{}.{:016x}", what, monitor); }

// As it's saved: "3840x2160@30"; "" for the one it prefers.
std::string words(const shared::ScreenMode& m) { return m.w_ ? std::format("{}x{}@{}", m.w_, m.h_, m.hz_) : std::string{}; }
std::optional<shared::ScreenMode> mode(const std::string& s) {
    unsigned w = 0, h = 0, hz = 0;
    if (std::sscanf(s.c_str(), "%ux%u@%u", &w, &h, &hz) != 3 || !w || !h || !hz || w > 0xffff || h > 0xffff || hz > 1000) return std::nullopt;
    return shared::ScreenMode{static_cast<uint16_t>(w), static_cast<uint16_t>(h), static_cast<uint16_t>(hz)};
}
std::string modeNow() { return g_mode_try ? *g_mode_try : ConfigService::get(key("mode"), ""); }

bool     offered(uint32_t p) { return p == 100 || p == 125 || p == 150 || p == 200 || p == 300; }
uint32_t savedScale(bool of_monitor) {
    if (of_monitor && !g_monitor) return 100;
    const auto p = static_cast<uint32_t>(std::strtoul(ConfigService::get(of_monitor ? key("scale") : kLaptopScale, "100").c_str(), nullptr, 10));
    return offered(p) ? p : 100u;
}
void scales() {
    if (!g_hw.scale) return;
    g_hw.scale(false, static_cast<float>(savedScale(false)) / 100.0f);
    if (g_monitor) g_hw.scale(true, static_cast<float>(savedScale(true)) / 100.0f);
}
bool lidShut() { return g_hw.lid_shut && g_hw.lid_shut(); }
bool canSame() { return g_hw.can_same && g_hw.can_same(); }
bool apply(const Choice& c) {
    if (!g_hw.use || !g_hw.use(screens::use(c, g_monitor != 0, lidShut()))) return false;
    scales();
    return true;
}
Choice savedChoice() {
    Choice c = g_monitor ? screens::parse(ConfigService::get(key("screens"), "")) : Choice{};
    if (c.show == Show::Same && !canSame()) c.show = Show::Both;
    return c;
}
void tell() {
    const auto st = ScreensService::state();
    broadcast(kName, static_cast<uint32_t>(O::Changed), &st);
}
// What nobody could see to undo, if it went wrong.
bool mustKeep(const Choice& was, const Choice& now) { return now.show != was.show && now.show != Show::Both; }

}  // namespace

shared::ScreensState ScreensService::state() noexcept {
    shared::ScreensState st{};
    st.monitor_ = g_monitor != 0;
    st.show_ = static_cast<uint32_t>(g_now.show);
    st.monitor_main_ = g_now.monitor_main;
    st.monitor_left_ = g_now.monitor_left;
    st.lid_shut_ = lidShut();
    st.keep_ = g_back ? static_cast<uint32_t>(g_back->show) + 1 : 0;
    st.laptop_scale_pct_ = savedScale(false);
    st.monitor_scale_pct_ = savedScale(true);
    if (g_hw.size) {
        const Size l = g_hw.size(false), m = g_monitor ? g_hw.size(true) : Size{};
        st.laptop_w_ = l.w; st.laptop_h_ = l.h; st.monitor_w_ = m.w; st.monitor_h_ = m.h;
    }
    if (g_monitor) {
        if (g_hw.mode) st.monitor_mode_ = g_hw.mode();
        if (g_mode_try) {
            st.mode_keep_ = 1;
            st.mode_back_ = mode(g_mode_was).value_or(shared::ScreenMode{});
        }
        st.can_same_ = canSame();
        std::snprintf(st.name_, sizeof(st.name_), "%s", g_hw.name ? g_hw.name().c_str() : "");
    }
    return st;
}

void ScreensService::init(Hooks hooks) noexcept {
    g_hw = std::move(hooks);
    g_back.reset();
    g_now = {};
    g_monitor = g_hw.monitor ? g_hw.monitor() : 0;
    g_now = savedChoice();
    if (!apply(g_now)) LOG_WARN("ScreensService: the screens didn't take the saved choice, {}", screens::words(g_now));
}

void ScreensService::changed() noexcept {
    const uint64_t there = g_hw.monitor ? g_hw.monitor() : 0;
    const bool another = there != g_monitor;
    if (another) {        // another one, or none: its own choice, and nothing left to keep
        g_monitor = there;
        g_back.reset();
        g_mode_try.reset();
        g_now = savedChoice();
    }
    if (!apply(g_now)) LOG_WARN("ScreensService: the screens didn't take {}", screens::words(g_now));
    tell();
    if (another && g_on_monitor) g_on_monitor();
}

bool ScreensService::set(Choice c) noexcept {
    if (!g_monitor || c == g_now || (c.show == Show::Same && !canSame())) return false;
    if (!apply(c)) {
        LOG_WARN("ScreensService: the screens didn't take {}", screens::words(c));
        (void)apply(g_now);
        return false;
    }
    // (One tried after another goes back to the one that was kept.)
    const Choice kept = g_back.value_or(g_now);
    g_now = c;
    g_back.reset();
    if (mustKeep(kept, c)) {
        g_back = kept;
        g_until = Clock::now() + std::chrono::seconds(shared::kScreensKeepSecs);
    } else {
        ConfigService::set(key("screens"), screens::words(c));
    }
    LOG_INFO("ScreensService: {}{}", screens::words(c), g_back ? ", if it's kept" : "");
    tell();
    return true;
}

bool ScreensService::setScale(bool of_monitor, uint32_t pct) noexcept {
    if (!offered(pct) || (of_monitor && !g_monitor)) return false;
    ConfigService::set(of_monitor ? key("scale") : kLaptopScale, std::to_string(pct));
    if (g_hw.scale) g_hw.scale(of_monitor, static_cast<float>(pct) / 100.0f);
    tell();
    return true;
}

std::optional<shared::ScreenMode> ScreensService::modeFor(uint64_t monitor_key) noexcept {
    if (!monitor_key) return std::nullopt;
    return mode(monitor_key == g_monitor && g_mode_try ? *g_mode_try : ConfigService::get(key("mode", monitor_key), ""));
}

bool ScreensService::setMode(shared::ScreenMode m) noexcept {
    if (!g_monitor || !g_hw.relight) return false;
    if (m.w_ && !(g_hw.modes && std::ranges::contains(g_hw.modes(), m))) return false;
    const std::string now = words(m), was = g_mode_try ? g_mode_was : ConfigService::get(key("mode"), "");
    if (now == modeNow()) return true;
    g_mode_try = now;
    g_mode_was = was;
    g_mode_until = Clock::now() + std::chrono::seconds(shared::kScreensKeepSecs);
    if (now == was) g_mode_try.reset();                  // (back to the one that was kept)
    g_hw.relight();
    LOG_INFO("ScreensService: the monitor at {}{}", now.empty() ? "the mode it prefers" : now, g_mode_try ? ", if it's kept" : "");
    tell();
    return true;
}

void ScreensService::onMonitor(std::function<void()> told) noexcept { g_on_monitor = std::move(told); }

std::string ScreensService::monitorName() noexcept {
    if (!g_monitor || !g_hw.name) return {};
    return g_hw.name();
}

bool ScreensService::mainIsMonitor() noexcept {
    const auto how = screens::use(g_now, g_monitor != 0, lidShut());
    return g_monitor != 0 && (how.monitor_first || !how.laptop);
}

void ScreensService::poll(Clock::time_point now) noexcept {
    if (g_mode_try && now >= g_mode_until) {
        LOG_INFO("ScreensService: the monitor's mode not kept, back to {}", g_mode_was.empty() ? "the one it prefers" : g_mode_was);
        g_mode_try.reset();
        if (g_hw.relight) g_hw.relight();
        tell();
    }
    if (!g_back || now < g_until) return;
    if (!apply(*g_back)) {                               // (a text console has the screens, say: later, then)
        g_until = now + std::chrono::seconds(3);
        return;
    }
    LOG_INFO("ScreensService: not kept, back to {}", screens::words(*g_back));
    g_now = *g_back;
    g_back.reset();
    tell();
}

void ScreensService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    switch (static_cast<O>(msg.opcode_)) {
    case O::Get: break;
    case O::Set: {
        shared::ScreensRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (req.show_ <= 3) (void)set({static_cast<Show>(req.show_), req.monitor_main_ != 0, req.monitor_left_ != 0});
        break;
    }
    case O::Keep:
        if (g_mode_try) {
            ConfigService::set(key("mode"), *g_mode_try);
            g_mode_try.reset();
        }
        if (g_back) {
            g_back.reset();
            ConfigService::set(key("screens"), screens::words(g_now));
        }
        tell();                                          // (too late, or nothing to keep: as it is)
        break;
    case O::GetModes: {
        shared::ScreenModes all{};
        if (g_monitor && g_hw.modes)
            for (const auto& m : g_hw.modes())
                if (all.count_ < std::size(all.modes_)) all.modes_[all.count_++] = m;
        if (g_monitor && g_hw.preferred) all.preferred_ = g_hw.preferred();
        if (client) reply(msg, client, kName, msg.opcode_, &all);
        return;
    }
    case O::SetMode: {
        shared::ScreenModeRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        (void)setMode(req.mode_);
        break;
    }
    case O::SetScale: {
        shared::ScreenScaleRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        (void)setScale(req.of_monitor_ != 0, req.pct_);
        break;
    }
    default: return;
    }
    const auto st = state();
    if (client) reply(msg, client, kName, msg.opcode_, &st);
}

}  // namespace fbx::xserver
