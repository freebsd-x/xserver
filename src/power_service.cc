#include "xserver/power_service.h"
#include "xserver/config_service.h"
#include "xserver/sleep_service.h"
#include "xserver/headless_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/xbus_reply.h"
#include "xserver/async_shell.h"
#include "xserver/lock_service.h"
#include "xserver/power_profile_service.h"
#include "xserver/ipc_socket.h"
#include <sys/types.h>
#include <sys/sysctl.h>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <thread>

// Forward-declared in main.cc — broadcasts a message to every connected client.
namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

namespace {
// Both start as "do nothing": a computer that's never been told to doesn't sleep by itself.
constexpr const char* kLidKey   = "power.lid_action";
constexpr const char* kSleepKey = "power.sleep_after";
uint32_t stored(const char* key) {
    return static_cast<uint32_t>(std::strtoul(ConfigService::get(key, "0").c_str(), nullptr, 10));
}
const auto g_started = std::chrono::steady_clock::now();
}  // namespace

// ── Static state ────────────────────────────────────────────────────────────

uint32_t               PowerService::last_on_ac_            = 0xFF;    // uninitialised

// ── ACPI helpers ─────────────────────────────────────────────────────────────

shared::PowerState PowerService::getPowerState() noexcept {
    shared::PowerState st{};
    st.time_remaining_ = 0xFFFFFFFFu; // unknown until sysctl succeeds

    // hw.acpi.acline: 0 = on battery, 1 = on AC
    int acline = 1;
    size_t len = sizeof(acline);
    if (sysctlbyname("hw.acpi.acline", &acline, &len, nullptr, 0) == 0)
        st.on_ac_ = static_cast<uint32_t>(acline);
    else
        st.on_ac_ = 1; // assume AC if sysctl missing (desktop)

    // hw.acpi.battery.life: 0–100
    int life = 100;
    len = sizeof(life);
    if (sysctlbyname("hw.acpi.battery.life", &life, &len, nullptr, 0) == 0)
        st.battery_life_ = static_cast<uint32_t>(life);
    else
        st.battery_life_ = 100;

    // hw.acpi.battery.state: 0=high/discharging, 1=low, 2=critical,
    //   4=charging, 7=absent. Map to protocol: 0=discharging,1=charging,
    //   2=full,3=absent.
    int bstate = 0;
    len = sizeof(bstate);
    if (sysctlbyname("hw.acpi.battery.state", &bstate, &len, nullptr, 0) == 0) {
        if (bstate == 7)
            st.battery_state_ = 3; // absent
        else if (bstate == 4)
            st.battery_state_ = 1; // charging
        else if (life >= 99 && acline)
            st.battery_state_ = 2; // full
        else
            st.battery_state_ = 0; // discharging
    } else {
        // No hw.acpi.battery at all: a desktop (this iMac), with no battery to show.
        // (It said "full", and the taskbar showed a battery at 100%.)
        st.battery_state_ = 3; // absent
    }

    // hw.acpi.battery.time: minutes remaining; -1 if unknown/charging
    int btime = -1;
    len = sizeof(btime);
    if (sysctlbyname("hw.acpi.battery.time", &btime, &len, nullptr, 0) == 0 && btime >= 0)
        st.time_remaining_ = static_cast<uint32_t>(btime);

    return st;
}

// ── Poll for AC/battery change and broadcast ──────────────────────────────────

void PowerService::pollAndBroadcast() noexcept {
    int acline = 1;
    size_t len = sizeof(acline);
    if (sysctlbyname("hw.acpi.acline", &acline, &len, nullptr, 0) != 0)
        return; // no ACPI (desktop without battery — skip)

    uint32_t on_ac = static_cast<uint32_t>(acline);
    if (on_ac == last_on_ac_) return; // no change
    last_on_ac_ = on_ac;

    std::cout << "[PowerService] AC state changed: " << (on_ac ? "plugged in" : "on battery") << "\n";

    PowerProfileService::onAcChanged(on_ac != 0);

    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Power", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::PowerOpcode::PowerChanged);
    shared::PowerState st = getPowerState();
    std::memcpy(msg.payload_, &st, sizeof(st));
    BroadcastXBusMessage(msg);
}

// ── Power off and restart ─────────────────────────────────────────────────────

void PowerService::leave(bool restart) noexcept {
    // A headless desktop is a test or a remote one beside the real desktop: the
    // computer isn't its to switch off.
    if (HeadlessService::isHeadless() || HeadlessService::isRemoteTest()) {
        std::cout << "[PowerService] headless: not " << (restart ? "restarting" : "powering off") << "\n" << std::flush;
        return;
    }
    // The system then ends this desktop too, as it does every program.
    std::thread([restart]() {
        try {
            const int rc = runPrivilegedOp(restart ? privops::kPowerRestart : privops::kPowerOff, "1");
            if (rc == 0) return;
            const char* why = rc == -EBUSY ? "An update is being installed. Try again when it has finished."
                            : rc == -EINVAL ? "The system service is an older version. This time, run sudo shutdown -r now in the Terminal."
                            : rc == kBrokerUnreachable ? kNoRootHelper
                            : "The system refused.";
            svc::tellUser("Power", restart ? "The computer wasn't restarted" : "The computer wasn't shut down", why);
        } catch (...) {}
    }).detach();
}

void PowerService::lidClosed() noexcept {
    // A lid that's shut as the desktop starts (a laptop on a desk, with a monitor) is
    // reported like one being shut: not a wish to have it asleep or off.
    if (std::chrono::steady_clock::now() - g_started < std::chrono::seconds(10)) return;
    switch (getLidPolicy()) {
    case shared::PowerLidAction::Suspend:  (void)SleepService::now("lid"); break;
    case shared::PowerLidAction::Shutdown: leave(false); break;
    default: break;
    }
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

void PowerService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                  const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<PowerOpcode>(msg.opcode_)) {

    case PowerOpcode::GetPowerState: {
        PowerState st = getPowerState();
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::Suspend:
        // Locks, waits for the locked screen to be shown, then xsessiond
        // suspends (acpiconf as the user did nothing: it needs root).
        std::cout << "[PowerService] Suspend requested\n";
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (!SleepService::now("power menu")) std::cout << "[PowerService] already going to sleep\n";
        break;

    case PowerOpcode::Hibernate:
        // FreeBSD's S4 doesn't resume dependably: not offered.
        std::cout << "[PowerService] Hibernate isn't supported\n";
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;

    case PowerOpcode::Reboot:
        std::cout << "[PowerService] Reboot requested\n";
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        leave(true);
        break;

    case PowerOpcode::SetLidPolicy: {
        PowerLidPolicyRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const auto want = static_cast<PowerLidAction>(req.action_);
        if (want == PowerLidAction::DoNothing || want == PowerLidAction::Suspend || want == PowerLidAction::Shutdown) {
            ConfigService::set(kLidKey, std::to_string(req.action_));
            std::cout << "[PowerService] Lid policy set to " << req.action_ << "\n" << std::flush;
        }
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::GetLidPolicy: {
        PowerLidPolicyRequest rep{};
        rep.action_ = static_cast<uint32_t>(getLidPolicy());
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &rep, sizeof(rep));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::SetSleepTimeout: {
        PowerSleepTimeoutRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        ConfigService::set(kSleepKey, std::to_string(req.seconds_));
        std::cout << "[PowerService] Sleep timeout set to " << req.seconds_ << "s\n";
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::GetSleepTimeout: {
        PowerSleepTimeoutRequest rep{};
        rep.seconds_ = getSleepTimeoutSeconds();
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &rep, sizeof(rep));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[PowerService] Unknown opcode: 0x"
                  << std::hex << msg.opcode_ << "\n";
        break;
    }
}

shared::PowerLidAction PowerService::getLidPolicy() noexcept {
    switch (stored(kLidKey)) {
    case 1:  return shared::PowerLidAction::Suspend;
    case 3:  return shared::PowerLidAction::Shutdown;
    default: return shared::PowerLidAction::DoNothing;
    }
}
uint32_t PowerService::getSleepTimeoutSeconds() noexcept { return stored(kSleepKey); }

} // namespace fbx::xserver
