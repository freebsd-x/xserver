// The settings a laptop has one of for plugged in and one for on battery (screen off,
// sleep): kept as `key` and `key`.battery, the one in use following the plug. Apart from
// the power service, so services that use them link without it (the round-trip test).
#include "xserver/power_service.h"
#include "xserver/config_service.h"

#include <atomic>
#include <string>
#include <utility>

namespace fbx::xserver {

namespace {
std::atomic<int> g_known{-1};                     // -1: not polled yet
std::atomic<bool (*)() noexcept> g_reader{nullptr};
}  // namespace

void PowerService::knownOnBattery(bool on_battery) noexcept { g_known = on_battery ? 1 : 0; }
void PowerService::setBatteryReader(bool (*reader)() noexcept) noexcept { g_reader = reader; }

bool PowerService::onBattery() noexcept {
    if (const int k = g_known; k >= 0) return k == 1;
    const auto reader = g_reader.load();
    return reader && reader();
}

std::string PowerService::setting(const std::string& key, const std::string& fallback) noexcept {
    if (onBattery())
        if (std::string v = ConfigService::get(key + ".battery"); !v.empty()) return v;
    return ConfigService::get(key, fallback);
}

std::pair<std::string, std::string> PowerService::settings(const std::string& key, const std::string& fallback) noexcept {
    std::string plugged = ConfigService::get(key, fallback);
    std::string battery = ConfigService::get(key + ".battery");
    if (battery.empty()) battery = plugged;
    return {std::move(plugged), std::move(battery)};
}

void PowerService::setSetting(const std::string& key, uint32_t which, const std::string& value) noexcept {
    if (which != static_cast<uint32_t>(shared::PowerSource::OnBattery)) ConfigService::set(key, value);
    if (which != static_cast<uint32_t>(shared::PowerSource::PluggedIn)) ConfigService::set(key + ".battery", value);
}

}  // namespace fbx::xserver
