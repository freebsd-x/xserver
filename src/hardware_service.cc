#include "xserver/hardware_service.h"
#include "xserver/audio_service.h"
#include "xserver/backlight_service.h"
#include "xserver/async_shell.h"
#include "xserver/backlight.h"
#include "xserver/ipc_socket.h"
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/soundcard.h>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <algorithm>
#include <cstring>

namespace fbx::xserver {

// Volume and backlight through their services, which know a headless run's
// aren't the machine's (and keep one notion of each).
static int readVolume() noexcept { return AudioService::getInstance().masterVolume(); }

static void writeVolume(uint32_t level) noexcept {
    AudioService::getInstance().setMasterVolume(static_cast<int>(std::min(level, 100u)));
}

bool HardwareService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Hardware") != 0) return false;

    shared::XBusMessage response = msg;
    shared::HardwareStatus status = getStatus();

    if (msg.opcode_ == static_cast<uint32_t>(shared::HardwareOpcode::GetBattery)) {
        std::memcpy(response.payload_, &status, sizeof(status));
    } else if (msg.opcode_ == static_cast<uint32_t>(shared::HardwareOpcode::GetBacklight)) {
        std::memcpy(response.payload_, &status, sizeof(status));
    } else if (msg.opcode_ == static_cast<uint32_t>(shared::HardwareOpcode::SetBacklight)) {
        // Callers send a HardwareStatus struct; extract backlight_level_ from it.
        shared::HardwareStatus req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        BacklightService::setLevel(std::min(req.backlight_level_, 100u));
    } else if (msg.opcode_ == static_cast<uint32_t>(shared::HardwareOpcode::GetVolume)) {
        int vol = readVolume();
        if (vol >= 0) status.volume_level_ = static_cast<uint32_t>(vol);
        std::memcpy(response.payload_, &status, sizeof(status));
    } else if (msg.opcode_ == static_cast<uint32_t>(shared::HardwareOpcode::SetVolume)) {
        // Callers send a HardwareStatus struct; extract volume_level_ from it.
        shared::HardwareStatus req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        writeVolume(req.volume_level_);
    }

    std::span<const uint8_t> resp_span(reinterpret_cast<const uint8_t*>(&response), sizeof(response));
    (void)client->sendMessage(resp_span);
    return true;
}

shared::HardwareStatus HardwareService::getStatus() noexcept {
    shared::HardwareStatus status{100, 1, 80, 50}; // Defaults

    // 1. Query Battery Life via FreeBSD sysctl
    int life = 0;
    size_t len = sizeof(life);
    if (sysctlbyname("hw.acpi.battery.life", &life, &len, nullptr, 0) == 0) {
        status.battery_life_ = static_cast<uint32_t>(life);
    }

    // 2. Query Battery State (0=discharging, 1=charging)
    int state = 0;
    len = sizeof(state);
    if (sysctlbyname("hw.acpi.battery.state", &state, &len, nullptr, 0) == 0) {
        status.battery_state_ = static_cast<uint32_t>(state);
    }

    // 3. Backlight: backlight(8) or ACPI video, as BacklightService reads it.
    status.backlight_level_ = BacklightService::getLevel();

    // 4. Query volume from /dev/mixer
    int vol = readVolume();
    if (vol >= 0) status.volume_level_ = static_cast<uint32_t>(vol);

    return status;
}

} // namespace fbx::xserver
