#include "xserver/aside.h"
#include "xserver/power_profile_service.h"
#include "xserver/config_service.h"
#include "xserver/headless_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/xbus_reply.h"
#include <sys/sysctl.h>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

// ── Static state ─────────────────────────────────────────────────────────────

std::atomic<shared::PowerProfileLevel> PowerProfileService::current_{shared::PowerProfileLevel::Balanced};
std::atomic<bool>         PowerProfileService::for_now_{false};
std::atomic<bool>         PowerProfileService::on_ac_{true};
uint32_t                  PowerProfileService::cpu_min_mhz_ = 0;
uint32_t                  PowerProfileService::cpu_max_mhz_ = 0;
uint32_t                  PowerProfileService::cpu_cur_mhz_ = 0;

// ── CPU frequency helpers ────────────────────────────────────────────────────

void PowerProfileService::readCpuFreqRange() noexcept {
    // Read dev.cpu.0.freq_levels — space-separated "freq/power" pairs
    char buf[2048] = {};   // (a dozen characters for each speed; some processors have thirty)
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("dev.cpu.0.freq_levels", buf, &len, nullptr, 0) != 0) {
        cpu_min_mhz_ = 0;
        cpu_max_mhz_ = 0;
        return;
    }

    std::istringstream ss(buf);
    std::string token;
    uint32_t first_freq = 0, last_freq = 0;
    bool any = false;
    while (ss >> token) {
        auto slash = token.find('/');
        if (slash == std::string::npos) continue;
        uint32_t freq = static_cast<uint32_t>(std::strtoul(token.c_str(), nullptr, 10));
        if (!any) { first_freq = freq; any = true; }
        last_freq = freq;
    }
    if (any) {
        // freq_levels is ordered highest-to-lowest
        cpu_max_mhz_ = first_freq;
        cpu_min_mhz_ = last_freq;
    }

    // Read current frequency
    int cur = 0;
    len = sizeof(cur);
    if (sysctlbyname("dev.cpu.0.freq", &cur, &len, nullptr, 0) == 0)
        cpu_cur_mhz_ = static_cast<uint32_t>(cur);
}

void PowerProfileService::init() noexcept {
    readCpuFreqRange();
    std::cout << "[PowerProfileService] init: min=" << cpu_min_mhz_
              << " max=" << cpu_max_mhz_ << " cur=" << cpu_cur_mhz_ << " MHz\n";
    // PowerService says which it is when it first looks; without a charger to look at, the
    // kept choice comes back here.
    int ac = 0;
    size_t len = sizeof(ac);
    if (::sysctlbyname("hw.acpi.acline", &ac, &len, nullptr, 0) != 0 && !ConfigService::get("power.profile", "").empty())
        applyProfile(chosen(), false);
}

// ── Apply profile ────────────────────────────────────────────────────────────

// `chosen`: by the user, so it's kept and comes back next time; otherwise it only follows
// the charger. The setting itself is the root daemon's to make (power.profile).
void PowerProfileService::applyProfile(shared::PowerProfileLevel level, bool chosen) noexcept
{
    using L = shared::PowerProfileLevel;
    const char* arg = level == L::Performance ? "performance" : level == L::Balanced ? "balanced" : "saver";
    auto finish = [level, chosen](int rc) {
        if (rc == 0) {
            current_ = level;
            if (chosen) ConfigService::set("power.profile", std::to_string(static_cast<uint32_t>(level)));
        } else if (chosen) {
            svc::tellUser("Power", "The power profile wasn't changed",
                          rc == -ENOTSUP ? "This computer's processor has no such setting."
                          : rc == -EINVAL ? "Restart the computer first, to finish the last update."
                          : rc == kBrokerUnreachable ? kNoRootHelper : "The system refused.");
        }
        const shared::PowerProfileState st = getState();   // as it is now, changed or not
        svc::broadcast("com.freebsdx.PowerProfile", static_cast<uint32_t>(shared::PowerProfileOpcode::ProfileChanged), &st);
    };
    if (HeadlessService::isHeadless() || HeadlessService::isRemoteTest()) { finish(0); return; }   // the processor isn't a test's to set
    try {
        aside([arg, finish]() { try { finish(runPrivilegedOp(privops::kPowerProfile, arg)); } catch (...) {} });
    } catch (...) {}
}

shared::PowerProfileLevel PowerProfileService::chosen() noexcept {
    const auto v = std::strtoul(ConfigService::get("power.profile", "1").c_str(), nullptr, 10);
    return v <= 3 ? static_cast<shared::PowerProfileLevel>(v) : shared::PowerProfileLevel::Balanced;
}

// ── State helper ─────────────────────────────────────────────────────────────

shared::PowerProfileState PowerProfileService::getState() noexcept {
    int cur = 0;
    size_t len = sizeof(cur);
    if (sysctlbyname("dev.cpu.0.freq", &cur, &len, nullptr, 0) != 0) cur = 0;

    shared::PowerProfileState st{};
    st.profile_      = static_cast<uint32_t>(current_.load());
    st.cpu_freq_mhz_ = cur > 0 ? static_cast<uint32_t>(cur) : cpu_cur_mhz_;
    st.cpu_max_mhz_  = cpu_max_mhz_;
    st.cpu_min_mhz_  = cpu_min_mhz_;
    st.for_now_      = for_now_ ? 1u : 0u;
    return st;
}

// ── onAcChanged ──────────────────────────────────────────────────────────────

void PowerProfileService::onAcChanged(bool on_ac) noexcept {
    on_ac_ = on_ac;
    if (!for_now_) applyChosen();
}

void PowerProfileService::applyChosen() noexcept {
    // On battery a balanced computer saves power; anything else was asked for, and stays.
    using L = shared::PowerProfileLevel;
    const L want = chosen();
    applyProfile(!on_ac_ && want == L::Balanced ? L::PowerSaver : want, false);
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

bool PowerProfileService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                         const shared::XBusMessage& msg) noexcept
{
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<PowerProfileOpcode>(msg.opcode_)) {

    case PowerProfileOpcode::GetProfile: {
        // Off the event loop: asking how fast the processor runs now waits for its first
        // core to be free, a tenth of a second when it's busy.
        aside([client, resp]() mutable {
            const PowerProfileState st = getState();
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &st, sizeof(st));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        });
        return true;
    }

    case PowerProfileOpcode::SetProfile: {
        PowerProfileRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        auto level = static_cast<PowerProfileLevel>(req.profile_);
        const bool back = req.how_long_ == static_cast<uint32_t>(HowLong::Back), now = req.how_long_ == static_cast<uint32_t>(HowLong::ForNow);
        if (back) {
            if (for_now_.exchange(false)) applyChosen();
        } else if (req.profile_ <= static_cast<uint32_t>(PowerProfileLevel::Emergency)) {
            for_now_ = now;
            applyProfile(level, !now);
        }
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        return true;
    }

    case PowerProfileOpcode::ListProfiles: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));

        // 4 profiles total
        if (page < 4) {
            static const struct {
                PowerProfileLevel level;
                const char* name;
                const char* desc;
            } kProfiles[4] = {
                { PowerProfileLevel::Performance, "Performance",
                  "Maximum CPU frequency, C1 idle state" },
                { PowerProfileLevel::Balanced, "Balanced",
                  "Mid CPU frequency, C2 idle state" },
                { PowerProfileLevel::PowerSaver, "Power Saver",
                  "Minimum CPU frequency, C3 idle state" },
                { PowerProfileLevel::Emergency, "Emergency",
                  "Minimum CPU frequency, C3, dim display" },
            };

            PowerProfilePage pp{};
            pp.page_    = page;
            pp.total_   = 4;
            pp.profile_ = static_cast<uint32_t>(kProfiles[page].level);
            std::strncpy(pp.name_,        kProfiles[page].name, sizeof(pp.name_) - 1);
            std::strncpy(pp.description_, kProfiles[page].desc, sizeof(pp.description_) - 1);

            resp.opcode_ = static_cast<uint32_t>(PowerProfileOpcode::ProfilePage);
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &pp, sizeof(pp));
            (void)client->sendSurely(
                {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        }
        return true;
    }

    default:
        std::cerr << "[PowerProfileService] Unknown opcode: 0x"
                  << std::hex << msg.opcode_ << "\n";
        return false;
    }
}

} // namespace fbx::xserver
