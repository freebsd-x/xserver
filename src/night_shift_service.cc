#include "xserver/night_shift_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/nightlight_service.h"
#include <cstring>

namespace fbx::xserver {

bool NightShiftService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                       const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.NightShift") != 0) return false;

    using Op = shared::NightShiftOpcode;
    shared::XBusMessage response = msg;
    switch (static_cast<Op>(msg.opcode_)) {
    case Op::GetState: {
        const shared::NightShiftState st = nightshift::fromLight(NightLightService::state());
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &st, sizeof(st));
        break;
    }
    case Op::SetConfig: {
        shared::NightShiftConfig cfg{};
        std::memcpy(&cfg, msg.payload_, sizeof(cfg));
        shared::NightLightState st = NightLightService::state();
        st.enabled_ = cfg.enabled_ ? 1u : 0u;
        // (Switched off by the shell's schedule, it comes with 0: how warm it was is kept.)
        if (cfg.enabled_ || cfg.intensity_ != 0) st.temperature_k_ = nightshift::kelvin(cfg.intensity_);
        NightLightService::set(st);
        break;
    }
    default: break;
    }
    (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
    return true;
}

} // namespace fbx::xserver
