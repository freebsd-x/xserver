#include "xserver/idle_service.h"
#include "xserver/session_service.h"
#include "xserver/config_service.h"
#include "xserver/lock_service.h"
#include "xserver/power_service.h"
#include "xserver/sleep_service.h"
#include "xserver/screen_timeout_service.h"
#include "shared/event_log.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver {

namespace {
using Clock = std::chrono::steady_clock;

IdleService::Hooks g_hooks;
Clock::time_point g_last_input = Clock::now();
Clock::time_point g_locked_at;
std::optional<Clock::time_point> g_worked_at;   // when the computer was last at work by itself
bool g_was_locked = false;
idle::Phase g_phase = idle::Phase::Active;
bool g_lid_closed = false;
bool g_slept = false;             // asked to sleep since the last input
// Who holds idle off: each client once, however often it asks, and not beyond its end.
std::vector<std::weak_ptr<IpcSocket>> g_holders;

bool sameClient(const std::weak_ptr<IpcSocket>& a, const std::shared_ptr<IpcSocket>& b) {
    return a.lock() == b;
}

uint32_t secondsSince(Clock::time_point t) {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - t).count());
}

// `why`: what brought the screen back (a key, the mouse, the lid ...), for the event line.
void setPhase(idle::Phase p, const char* why = nullptr) {
    if (p == g_phase) return;
    const idle::Phase was = g_phase;
    g_phase = p;
    if (p == idle::Phase::Active)
        fbx::event::info(std::string("Screen on") + (was == idle::Phase::Off ? ", woken by " : ", from dimmed, by ")
                         + (why ? why : "activity"));
    else
        fbx::event::info(std::string(p == idle::Phase::Dim ? "Screen dimmed" : "Screen off")
                         + " (idle " + std::to_string(secondsSince(g_last_input)) + " s)");
    if (g_hooks.set_phase) g_hooks.set_phase(p);
}

bool holding() {
    std::erase_if(g_holders, [](const auto& w) { return w.expired(); });
    return !g_holders.empty();
}

void reply(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client) {
    if (!client) return;
    shared::IdleState st{};
    st.held_ = holding() || (g_hooks.held && g_hooks.held()) ? 1u : 0u;
    st.phase_ = static_cast<uint32_t>(g_phase);
    shared::XBusMessage m = msg;
    std::memset(m.payload_, 0, sizeof(m.payload_));
    std::memcpy(m.payload_, &st, sizeof(st));
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
}  // namespace

void IdleService::init(Hooks hooks) noexcept { g_hooks = std::move(hooks); }

idle::Phase IdleService::phase() noexcept { return g_phase; }

bool IdleService::noteInput(const char* why) noexcept {
    g_last_input = Clock::now();
    g_slept = false;
    // Lid closed (a key brushed as it shut, an external keyboard): it stays dark, and
    // the key goes nowhere.
    if (g_lid_closed) return true;
    const bool woke = g_phase == idle::Phase::Off;
    setPhase(idle::Phase::Active, why);
    return woke;
}

bool IdleService::lidClosed() noexcept { return g_lid_closed; }

void IdleService::setLid(bool closed) noexcept {
    if (closed == g_lid_closed) return;
    g_lid_closed = closed;
    fbx::event::info(closed ? "Lid closed" : "Lid opened");
    if (!closed) {
        g_last_input = Clock::now();
        g_slept = false;
        setPhase(idle::Phase::Active, "opening the lid");
    }
    tick();   // now, not within the second
}

void IdleService::onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept {
    std::erase_if(g_holders, [&](const auto& w) { return w.expired() || sameClient(w, client); });
}

void IdleService::tick() noexcept {
    // Behind (switching user): the desktop in front dims, locks and sleeps.
    if (SessionService::behind()) { g_last_input = Clock::now(); return; }
    const bool locked = LockService::isLocked();
    if (locked && !g_was_locked) g_locked_at = Clock::now();
    g_was_locked = locked;

    const bool held = holding() || (g_hooks.held && g_hooks.held());
    // Held until now: idle starts again from here, not from the last key.
    if (held && !locked) g_last_input = Clock::now();

    if (g_hooks.working && g_hooks.working()) g_worked_at = Clock::now();

    idle::Settings s;
    s.lock_secs = LockService::timeoutSeconds();
    s.off_secs = ScreenTimeoutService::seconds();
    s.locked_off_secs = static_cast<uint32_t>(std::strtoul(ConfigService::get("idle.locked_off_secs", "30").c_str(), nullptr, 10));
    s.sleep_secs = PowerService::getSleepTimeoutSeconds();
    idle::Now n;
    n.idle_secs = secondsSince(g_last_input);
    if (g_worked_at) n.work_secs = secondsSince(*g_worked_at);
    n.locked = locked;
    n.locked_secs = locked ? secondsSince(g_locked_at) : 0;
    n.held = held;
    n.at_greeter = g_hooks.at_greeter && g_hooks.at_greeter();
    n.lid_closed = g_lid_closed;
    n.slept = g_slept;

    const idle::Decision d = idle::decide(s, n);
    if (d.lock && !locked) {
        LockService::lock("idle");
        g_locked_at = Clock::now();
        g_was_locked = true;
    }
    setPhase(d.phase);
    if (d.sleep) {
        g_slept = true;
        (void)SleepService::now("no input");
    }
}

void IdleService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::IdleOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::Hold:
        if (client && std::none_of(g_holders.begin(), g_holders.end(), [&](const auto& w) { return sameClient(w, client); })) {
            g_holders.push_back(client);
            std::cout << "[Idle] Held off by a client\n" << std::flush;
        }
        reply(msg, client);
        break;
    case O::Release:
        std::erase_if(g_holders, [&](const auto& w) { return sameClient(w, client); });
        reply(msg, client);
        break;
    case O::GetState:
        reply(msg, client);
        break;
    default: break;
    }
}

}  // namespace fbx::xserver
