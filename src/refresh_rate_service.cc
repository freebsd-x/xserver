#include "xserver/refresh_rate_service.h"
#include "shared/logger.h"
#include "xserver/config_service.h"
#include "xserver/xbus_reply.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace fbx::xserver {

namespace {

using namespace svc;
using Clock = std::chrono::steady_clock;
using O     = shared::RefreshRateOpcode;

constexpr const char* kName = "com.freebsdx.RefreshRate";
constexpr const char* kKey  = "display.refresh_hz";

RefreshRateService::Hooks g_screen;
uint32_t                  g_back_to = 0;   // the rate before, while the new one isn't kept
Clock::time_point         g_until;

std::vector<uint32_t> rates() { return g_screen.rates ? g_screen.rates() : std::vector<uint32_t>{}; }
uint32_t current() { return g_screen.current ? g_screen.current() : 0; }
bool has(uint32_t hz) { return hz != 0 && std::ranges::contains(rates(), hz); }

shared::RefreshRateState state() {
    shared::RefreshRateState st{};
    st.current_hz_ = current();
    st.back_to_hz_ = g_back_to;
    for (uint32_t hz : rates())
        if (st.count_ < std::size(st.rates_)) st.rates_[st.count_++] = hz;
    return st;
}
void changed() {
    const auto st = state();
    broadcast(kName, static_cast<uint32_t>(O::RateChanged), &st);
}

void set(uint32_t hz) {
    const uint32_t was = current();
    if (hz == was || !has(hz)) return;
    if (!g_screen.apply || !g_screen.apply(hz)) {
        LOG_WARN("RefreshRateService: the screen didn't take {} Hz", hz);
        return;
    }
    // (One tried after another goes back to the one that was kept, not to one nobody has seen work.)
    const uint32_t kept = g_back_to ? g_back_to : was;
    g_back_to = hz == kept ? 0 : kept;
    g_until   = Clock::now() + std::chrono::seconds(shared::kRefreshRateKeepSecs);
    LOG_INFO("RefreshRateService: {} Hz{}", hz, g_back_to ? ", if it's kept" : "");
    changed();
}

}  // namespace

void RefreshRateService::init(Hooks hooks) noexcept {
    g_screen  = std::move(hooks);
    g_back_to = 0;
    const auto saved = static_cast<uint32_t>(std::strtoul(ConfigService::get(kKey, "0").c_str(), nullptr, 10));
    if (has(saved) && saved != current() && g_screen.apply && !g_screen.apply(saved))
        LOG_WARN("RefreshRateService: the screen didn't take the saved {} Hz", saved);
}

void RefreshRateService::poll(Clock::time_point now) noexcept {
    if (!g_back_to || now < g_until) return;
    if (has(g_back_to) && !(g_screen.apply && g_screen.apply(g_back_to))) {   // (another screen by now: its own)
        g_until = now + std::chrono::seconds(3);         // (a text console has the screen, say: later, then)
        return;
    }
    LOG_INFO("RefreshRateService: not kept, back to {} Hz", g_back_to);
    g_back_to = 0;
    changed();
}

void RefreshRateService::handleMessage(const shared::XBusMessage& msg,
                                       std::shared_ptr<IpcSocket> client) noexcept {
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetRate: break;
    case O::SetRate: {
        shared::RefreshRateRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        set(req.hz_);
        break;
    }
    case O::KeepRate:
        if (!g_back_to) break;                           // (too late, or nothing to keep)
        g_back_to = 0;
        ConfigService::set(kKey, std::to_string(current()));
        changed();
        break;
    default: return;
    }
    const auto st = state();
    if (client) reply(msg, client, kName, msg.opcode_, &st);
}

}  // namespace fbx::xserver
