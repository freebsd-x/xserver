#include "xserver/display_scale_service.h"
#include "xserver/config_service.h"

#include <cstdlib>
#include <string>

namespace fbx::xserver {

namespace {
constexpr const char* kKey = "display.scale_pct";
std::function<void(uint32_t)> g_apply;

bool offered(uint32_t p) { return p == 100 || p == 150 || p == 200 || p == 300; }
uint32_t saved() {
    const auto p = static_cast<uint32_t>(std::strtoul(ConfigService::get(kKey, "100").c_str(), nullptr, 10));
    return offered(p) ? p : 100u;
}
}  // namespace

void DisplayScaleService::init(std::function<void(uint32_t)> apply) noexcept {
    g_apply = std::move(apply);
    if (g_apply) g_apply(saved());
}

bool DisplayScaleService::set(uint32_t pct) noexcept {
    if (!offered(pct)) return false;
    ConfigService::set(kKey, std::to_string(pct));
    if (g_apply) g_apply(pct);
    return true;
}

}  // namespace fbx::xserver
