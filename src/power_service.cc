#include "xserver/aside.h"
#include "xserver/power_service.h"
#include "xserver/session_service.h"
#include "xserver/backlight_service.h"
#include "xserver/config_service.h"
#include "xserver/sleep_service.h"
#include "xserver/headless_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/system_mark.h"
#include "xserver/xbus_reply.h"
#include "xserver/async_shell.h"
#include "xserver/lock_service.h"
#include "xserver/power_profile_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/battery_policy.h"
#include "xserver/event_loop.h"
#include "shared/event_log.h"
#include <dev/acpica/acpiio.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <fstream>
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

std::atomic<uint32_t>  PowerService::last_on_ac_{0xFF};    // uninitialised

// ── ACPI helpers ─────────────────────────────────────────────────────────────

namespace {
// What the battery says: from /dev/acpi (readable by everyone), or, in a headless run
// given FBX_TEST_BATTERY, from that file ("on_ac percent state-bits rate remaining full"),
// so a test can be on battery, nearly empty, or charging.
struct Reading {
    bool present = false, on_ac = true;
    int percent = 100, bits = battery::kAbsent;
    uint32_t rate = battery::kAcpiUnknown, remaining = battery::kAcpiUnknown, full = battery::kAcpiUnknown;
};

const char* testBattery() {
    static const char* f = [] {
        const char* e = std::getenv("FBX_TEST_BATTERY");
        return e && *e && HeadlessService::isHeadless() ? e : nullptr;
    }();
    return f;
}

Reading read() {
    Reading r;
    if (const char* f = testBattery()) {
        std::ifstream in(f);
        int on_ac = 1;
        if (in >> on_ac >> r.percent >> r.bits >> r.rate >> r.remaining >> r.full) {
            r.on_ac = on_ac != 0;
            r.present = r.bits != battery::kAbsent;
        }
        return r;
    }
    int v = 1;
    size_t len = sizeof(v);
    if (::sysctlbyname("hw.acpi.acline", &v, &len, nullptr, 0) == 0) r.on_ac = v != 0;
    len = sizeof(v);
    if (::sysctlbyname("hw.acpi.battery.life", &v, &len, nullptr, 0) == 0) r.percent = v;
    len = sizeof(v);
    if (::sysctlbyname("hw.acpi.battery.state", &v, &len, nullptr, 0) != 0) return r;   // no battery (a desktop)
    r.bits = v;
    r.present = v != battery::kAbsent;
    // The rate and capacities, for the times (hw.acpi.battery.time is often "unknown",
    // and there's none for "until full").
    if (const int fd = ::open("/dev/acpi", O_RDONLY | O_CLOEXEC); fd >= 0) {
        union acpi_battery_ioctl_arg arg{};
        arg.unit = 0;
        if (::ioctl(fd, ACPIIO_BATT_GET_BST, &arg) == 0) { r.rate = arg.bst.rate; r.remaining = arg.bst.cap; }
        arg = {};
        arg.unit = 0;
        if (::ioctl(fd, ACPIIO_BATT_GET_BIX, &arg) == 0) r.full = arg.bix.lfcap;
        ::close(fd);
    }
    return r;
}

battery::CriticalWatch g_critical;
// Before the first poll, the power settings read it now (power_settings.cc).
[[maybe_unused]] const bool g_reader_set = [] {
    PowerService::setBatteryReader([]() noexcept { const Reading r = read(); return r.present && !r.on_ac; });
    return true;
}();
}  // namespace

shared::PowerState PowerService::getPowerState() noexcept {
    shared::PowerState st{};
    const Reading r = read();
    st.on_ac_ = r.on_ac ? 1u : 0u;
    st.battery_life_ = static_cast<uint32_t>(std::clamp(r.percent, 0, 100));
    st.battery_state_ = r.present ? battery::protocolState(r.bits, r.on_ac) : 3u;
    st.time_remaining_ = st.battery_state_ == 0 ? battery::minutesLeft(r.remaining, r.rate) : battery::kUnknown;
    st.time_to_full_ = st.battery_state_ == 1 ? battery::minutesToFull(r.remaining, r.full, r.rate) : battery::kUnknown;
    st.critical_ = r.present && !r.on_ac && (r.percent <= battery::kCriticalPercent || battery::critical(r.bits)) ? 1u : 0u;
    st.recovery_ = hasRecovery() || (HeadlessService::isHeadless() && std::getenv("FBX_TEST_RECOVERY")) ? 1u : 0u;
    return st;
}

// Nearly empty on battery: said, then (a minute later, still unplugged) locked and asleep.
void PowerService::batteryTick() noexcept {
    if (SessionService::behind()) return;   // (the desktop in front puts it to sleep)
    const Reading r = read();
    if (!r.present) return;
    std::chrono::seconds grace = battery::kCriticalGrace;
    if (testBattery())
        if (const char* g = std::getenv("FBX_TEST_BATTERY_GRACE")) grace = std::chrono::seconds(std::atoi(g));
    switch (g_critical.step(!r.on_ac, r.percent, battery::critical(r.bits), std::chrono::steady_clock::now(), grace)) {
    case battery::CriticalWatch::Do::Warn:
        fbx::event::warn("Battery nearly empty (" + std::to_string(r.percent) + "%): going to sleep in "
                         + std::to_string(grace.count()) + " s unless plugged in");
        break;
    case battery::CriticalWatch::Do::Sleep:
        fbx::event::warn("Battery nearly empty (" + std::to_string(r.percent) + "%), still unplugged: going to sleep");
        (void)SleepService::now("battery nearly empty");
        break;
    case battery::CriticalWatch::Do::Nothing: break;
    }
}

// ── The charger, as devd tells of it ─────────────────────────────────────────

bool PowerService::chargerNews(std::string_view s) noexcept { return battery::chargerNews(s); }

namespace { int g_charger = -1; }   // devd's socket, on the desktop's loop

void PowerService::watchCharger(EventLoop& loop) noexcept {
    if (g_charger >= 0) return;
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, "/var/run/devd.seqpacket.pipe", sizeof(a.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return; }
    const auto heard = [&loop, fd] {
        bool news = false;
        for (char b[4096];;) {
            const ssize_t n = ::recv(fd, b, sizeof(b), 0);
            if (n > 0) { news = news || chargerNews({b, static_cast<size_t>(n)}); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            loop.removeFd(fd);                  // (devd stopped: looked for again at the poll)
            ::close(fd);
            g_charger = -1;
            break;
        }
        if (news) pollAndBroadcast();
    };
    if (!loop.addFd(fd, heard)) { ::close(fd); return; }
    g_charger = fd;
}

// ── Poll for AC/battery change and broadcast ──────────────────────────────────

void PowerService::pollAndBroadcast() noexcept {
    struct After { ~After() { batteryTick(); } } after;   // (nearly empty: said after "On battery")
    const Reading r = read();
    if (!r.present && !testBattery()) {
        int acline = 1;
        size_t len = sizeof(acline);
        if (sysctlbyname("hw.acpi.acline", &acline, &len, nullptr, 0) != 0)
            return; // no ACPI (desktop without battery — skip)
    }

    shared::PowerState st = getPowerState();
    // Told to every client when it's plugged in or out, and when the battery's
    // percent or state changes (the taskbar and the low-battery notices follow
    // within the poll, not the shell's own half-minute).
    static shared::PowerState last{};
    static bool told = false;
    const bool same = told && st.on_ac_ == last.on_ac_ && st.battery_life_ == last.battery_life_
                      && st.battery_state_ == last.battery_state_ && st.critical_ == last.critical_;
    last = st;
    told = true;

    const uint32_t on_ac = st.on_ac_;
    if (on_ac != last_on_ac_) {
        const bool first = last_on_ac_ == 0xFF;
        last_on_ac_ = on_ac;
        if (!first || !on_ac)   // (not "plugged in" at the start: only a change)
            fbx::event::info(on_ac ? "Plugged in (battery " + std::to_string(r.percent) + "%)"
                                   : "On battery (" + std::to_string(r.percent) + "%)");
        PowerProfileService::onAcChanged(on_ac != 0);
        knownOnBattery(on_ac == 0 && r.present);
        BacklightService::powerSourceChanged(on_ac == 0 && r.present);
    }
    if (same) return;

    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Power", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::PowerOpcode::PowerChanged);
    std::memcpy(msg.payload_, &st, sizeof(st));
    BroadcastXBusMessage(msg);
}

// ── Power off and restart ─────────────────────────────────────────────────────

void PowerService::leave(Leave how) noexcept {
    const bool restart = how != Leave::Off;
    // A headless desktop is a test or a remote one beside the real desktop: the
    // computer isn't its to switch off.
    if (HeadlessService::isHeadless() || HeadlessService::isRemoteTest()) {
        std::cout << "[PowerService] headless: not " << (how == Leave::Recovery ? "restarting into Recovery" : restart ? "restarting" : "powering off") << "\n" << std::flush;
        return;
    }
    // The system then ends this desktop too, as it does every program.
    aside([how, restart]() {
        try {
            const int rc = runPrivilegedOp(restart ? privops::kPowerRestart : privops::kPowerOff, how == Leave::Recovery ? "recovery" : "1");
            if (rc == 0) return;
            const char* why = rc == -EBUSY ? "An update is being installed. Try again when it has finished."
                            : rc == -EINVAL ? "The system service is an older version. This time, run sudo shutdown -r now in the Terminal."
                            : rc == kBrokerUnreachable ? kNoRootHelper
                            : rc == -ENOENT ? "This computer has no Recovery."
                            : "The system refused.";
            svc::tellUser("Power", restart ? "The computer wasn't restarted" : "The computer wasn't shut down", why);
        } catch (...) {}
    });
}

void PowerService::lidClosed() noexcept {
    // A lid that's shut as the desktop starts (a laptop on a desk, with a monitor) is
    // reported like one being shut: not a wish to have it asleep or off.
    if (std::chrono::steady_clock::now() - g_started < std::chrono::seconds(10)) return;
    switch (getLidPolicy()) {
    case shared::PowerLidAction::Suspend:  (void)SleepService::now("lid"); break;
    case shared::PowerLidAction::Shutdown: leave(Leave::Off); break;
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
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::Suspend:
        // Locks, waits for the locked screen to be shown, then xsessiond
        // suspends (acpiconf as the user did nothing: it needs root).
        std::cout << "[PowerService] Suspend requested\n";
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (!SleepService::now("power menu")) std::cout << "[PowerService] already going to sleep\n";
        break;

    case PowerOpcode::Hibernate:
        // FreeBSD's S4 doesn't resume dependably: not offered.
        std::cout << "[PowerService] Hibernate isn't supported\n";
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;

    case PowerOpcode::Reboot:
        std::cout << "[PowerService] Reboot requested\n";
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        leave(Leave::Restart);
        break;

    case PowerOpcode::RebootRecovery:
        std::cout << "[PowerService] Restart into Recovery requested\n";
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (client->isTrusted()) { leave(Leave::Recovery); break; }
        // An app's wish: the shell asks the open apps to close first, as for its own Restart.
        {
            XBusMessage wish{};
            wish.magic_ = XBUS_MAGIC;
            std::strncpy(wish.service_name_, "com.freebsdx.Power", sizeof(wish.service_name_) - 1);
            wish.opcode_ = static_cast<uint32_t>(PowerOpcode::RebootRecovery);
            BroadcastXBusMessage(wish);
        }
        break;

    case PowerOpcode::SetLidPolicy: {
        PowerLidPolicyRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const auto want = static_cast<PowerLidAction>(req.action_);
        if (want == PowerLidAction::DoNothing || want == PowerLidAction::Suspend || want == PowerLidAction::Shutdown) {
            ConfigService::set(kLidKey, std::to_string(req.action_));
            std::cout << "[PowerService] Lid policy set to " << req.action_ << "\n" << std::flush;
        }
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::GetLidPolicy: {
        PowerLidPolicyRequest rep{};
        rep.action_ = static_cast<uint32_t>(getLidPolicy());
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &rep, sizeof(rep));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::SetSleepTimeout: {
        PowerSleepTimeoutRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        setSetting(kSleepKey, req.which_, std::to_string(req.seconds_));
        std::cout << "[PowerService] Sleep timeout set to " << req.seconds_ << "s"
                  << (req.which_ == 1 ? " (plugged in)" : req.which_ == 2 ? " (on battery)" : "") << "\n";
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case PowerOpcode::GetSleepTimeout: {
        PowerSleepTimeoutRequest rep{};
        rep.seconds_ = getSleepTimeoutSeconds();
        const auto [plugged, battery] = settings(kSleepKey, "0");
        rep.plugged_in_secs_ = static_cast<uint32_t>(std::strtoul(plugged.c_str(), nullptr, 10));
        rep.on_battery_secs_ = static_cast<uint32_t>(std::strtoul(battery.c_str(), nullptr, 10));
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &rep, sizeof(rep));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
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
uint32_t PowerService::getSleepTimeoutSeconds() noexcept {
    return static_cast<uint32_t>(std::strtoul(setting(kSleepKey, "0").c_str(), nullptr, 10));
}


} // namespace fbx::xserver
