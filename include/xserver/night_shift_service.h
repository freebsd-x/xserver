#pragma once
#include "shared/protocol.h"
#include <algorithm>
#include <memory>

namespace fbx::xserver {
class IpcSocket;

// com.freebsdx.NightShift: Night Light by the name Quick Settings has for it, with how
// warm it is from 0 to 100 in place of a temperature. It keeps nothing itself.
class NightShiftService {
public:
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;
};

namespace nightshift {
// 0 = 6500 K, neutral; 100 = 2700 K, the warmest.
inline uint32_t kelvin(uint32_t intensity) noexcept { return 6500u - std::min(intensity, 100u) * 38u; }
inline shared::NightShiftState fromLight(const shared::NightLightState& l) noexcept {
    shared::NightShiftState s{};
    s.enabled_   = l.enabled_;
    s.intensity_ = (6500u - std::clamp(l.temperature_k_, 2700u, 6500u) + 19u) / 38u;
    s.auto_mode_ = l.schedule_enabled_;
    return s;
}
}  // namespace nightshift

} // namespace fbx::xserver
