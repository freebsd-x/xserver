#include "xserver/replace_file.h"
#include "xserver/nightlight_service.h"
#include "xserver/toggle_store.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <array>
#include <algorithm>
#include <functional>
#include <utility>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
std::function<void(const std::array<double, 9>&)> g_apply;   // tint hook (set via init)
// `by_hand`: till when (seconds since 1970) it stays as the user switched it, though its
// schedule says otherwise: kept, so that a restart in between doesn't switch it back.
shared::NightLightState load(long long* by_hand = nullptr) {
    shared::NightLightState st{};
    st.enabled_ = 0;
    st.temperature_k_ = 4000;      // sensible default (warm)
    st.schedule_enabled_ = 0;
    std::strncpy(st.from_time_, "22:00", sizeof(st.from_time_) - 1);
    std::strncpy(st.to_time_,   "06:00", sizeof(st.to_time_) - 1);

    std::ifstream f(toggle::path("nightlight"));
    if (f.is_open()) {
        std::string from, to;
        f >> st.enabled_ >> st.temperature_k_ >> st.schedule_enabled_ >> from >> to;
        long long until = 0;
        if (by_hand && f >> until) *by_hand = until;
        if (!from.empty()) std::strncpy(st.from_time_, from.c_str(), sizeof(st.from_time_) - 1);
        if (!to.empty())   std::strncpy(st.to_time_,   to.c_str(),   sizeof(st.to_time_) - 1);
    }
    return st;
}
void save(const shared::NightLightState& st, long long by_hand = 0) {
    (void)replaceFile(toggle::path("nightlight"), std::to_string(st.enabled_) + " " + std::to_string(st.temperature_k_) + " " + std::to_string(st.schedule_enabled_) +
                                                      " " + st.from_time_ + " " + st.to_time_ + (by_hand ? " " + std::to_string(by_hand) : "") + "\n");
}
void broadcast(const shared::NightLightState& st) {
    shared::XBusMessage b{};
    std::strncpy(b.service_name_, "com.freebsdx.NightLight", sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(shared::NightLightOpcode::StateChanged);
    std::memcpy(b.payload_, &st, sizeof(st));
    BroadcastXBusMessage(b);
}

// Push the current tint matrix to the installed hook (if any).
void pushTint(const shared::NightLightState& st) {
    if (g_apply) g_apply(NightLightService::computeMatrix(st));
}
// Whether it was within the schedule when last looked at; -1: not looked at yet.
int g_within = -1;

int minutes(const char* t) {
    int h = 0, m = 0;
    char end = 0;
    if (!t || std::sscanf(t, "%2d:%2d%c", &h, &m, &end) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}
// When its schedule next switches it; 0 without one.
long long nextChange(const shared::NightLightState& st) {
    const int a = minutes(st.from_time_), b = minutes(st.to_time_);
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    if (!st.schedule_enabled_ || a < 0 || b < 0 || a == b || !::localtime_r(&t, &local)) return 0;
    const int now = local.tm_hour * 60 + local.tm_min;
    const int left = ((NightLightService::within(st.from_time_, st.to_time_, now) ? b : a) - now + 1440) % 1440;
    return static_cast<long long>(t) - local.tm_sec + left * 60LL;
}
}  // namespace

shared::NightLightState NightLightService::state() noexcept { return load(); }

void NightLightService::set(const shared::NightLightState& st) noexcept {
    save(st); pushTint(st); broadcast(st);
}

bool NightLightService::within(const char* from, const char* to, int now) noexcept {
    const int a = minutes(from), b = minutes(to);
    if (a < 0 || b < 0 || a == b) return false;
    return a < b ? now >= a && now < b : now >= a || now < b;
}

void NightLightService::tick() noexcept {
    long long by_hand = 0;
    shared::NightLightState st = load(&by_hand);
    if (!st.schedule_enabled_) { g_within = -1; return; }
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    if (!::localtime_r(&t, &local)) return;
    const int in = within(st.from_time_, st.to_time_, local.tm_hour * 60 + local.tm_min) ? 1 : 0;
    if (in == g_within) return;
    const bool first = std::exchange(g_within, in) < 0;
    if (first && t < by_hand) return;                       // (the desktop started again meanwhile)
    if ((st.enabled_ != 0) == (in != 0)) return;
    st.enabled_ = static_cast<uint32_t>(in);
    set(st);
}

void NightLightService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::NightLightOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetState: {
        shared::NightLightState st = load();
        shared::XBusMessage m{};
        m.transaction_id_ = msg.transaction_id_;
        std::strncpy(m.service_name_, "com.freebsdx.NightLight", sizeof(m.service_name_) - 1);
        m.opcode_ = static_cast<uint32_t>(O::GetState);
        std::memcpy(m.payload_, &st, sizeof(st));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        break;
    }
    case O::SetEnabled: {   // no response — persist + broadcast
        shared::NightLightEnableRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        shared::NightLightState st = load();
        st.enabled_ = req.enabled_ ? 1u : 0u;
        save(st, nextChange(st)); pushTint(st); broadcast(st);
        break;
    }
    case O::SetTemperature: {
        shared::NightLightTempRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        long long by_hand = 0;
        shared::NightLightState st = load(&by_hand);
        if (req.temperature_k_ >= 2700 && req.temperature_k_ <= 6500)
            st.temperature_k_ = req.temperature_k_;
        save(st, by_hand); pushTint(st); broadcast(st);
        break;
    }
    case O::SetSchedule: {
        shared::NightLightScheduleRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.from_time_[sizeof(req.from_time_) - 1] = '\0';
        req.to_time_[sizeof(req.to_time_) - 1]     = '\0';
        shared::NightLightState st = load();
        st.schedule_enabled_ = req.enabled_ ? 1u : 0u;
        std::strncpy(st.from_time_, req.from_time_, sizeof(st.from_time_) - 1);
        std::strncpy(st.to_time_,   req.to_time_,   sizeof(st.to_time_) - 1);
        save(st); broadcast(st);
        g_within = -1;   // new times: look at once
        tick();
        break;
    }
    default: break;
    }
}

std::array<double, 9> NightLightService::computeMatrix(const shared::NightLightState& st) noexcept {
    if (!st.enabled_) return {1,0,0, 0,1,0, 0,0,1};
    // Warm tint: leave red at full, pull green/blue down as the temperature drops.
    // 6500K ≈ neutral (1,1,1); 2700K ≈ warmest (1, 0.78, 0.54). Linear in Kelvin.
    double k = std::clamp(static_cast<double>(st.temperature_k_), 2700.0, 6500.0);
    double frac = (k - 2700.0) / (6500.0 - 2700.0);        // 0 at 2700K, 1 at 6500K
    double g = 0.78 + frac * (1.0 - 0.78);
    double b = 0.54 + frac * (1.0 - 0.54);
    return {1.0, 0.0, 0.0,
            0.0, g,   0.0,
            0.0, 0.0, b};
}

void NightLightService::init(std::function<void(const std::array<double, 9>&)> apply) noexcept {
    g_apply = std::move(apply);
    g_within = -1;
    if (g_apply) g_apply(computeMatrix(load()));   // push current at startup
}

}  // namespace fbx::xserver
