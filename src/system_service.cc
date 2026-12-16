#include <sys/param.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/vmmeter.h>
#include <sys/resource.h>
#include <vm/vm_param.h>
#include <unistd.h>
#include <iostream>
#include <cstring>
#include <ctime>
#include <cstdio>
#include "xserver/system_service.h"
#include "xserver/load_figures.h"
#include "xserver/ipc_socket.h"

namespace fbx::xserver {

uint32_t SystemService::frame_count_ = 0;

shared::SystemInfo SystemService::getSystemStats() noexcept {
    shared::SystemInfo info{};

    // 1. The processor, since it was last asked (at least half a second)
    {
        static load::Pair before{};
        static timespec when{};
        static uint32_t usage = 0;
        timespec now{};
        ::clock_gettime(CLOCK_UPTIME, &now);
        const int64_t ms = (now.tv_sec - when.tv_sec) * 1000 + (now.tv_nsec - when.tv_nsec) / 1000000;
        if (const load::Pair p = load::processor(); ms >= 500 && p.b > before.b) {
            usage = static_cast<uint32_t>(100 * (p.a - before.a) / (p.b - before.b));
            before = p;
            when = now;
        }
        info.cpu_usage_ = usage;
    }

    // 2. Memory
    const load::Pair mem = load::memory();
    info.mem_used_mb_ = static_cast<uint32_t>(mem.a >> 20);
    info.mem_total_mb_ = static_cast<uint32_t>(mem.b >> 20);

    // 3. Get Battery Info
    int life = 0;
    size_t battery_len = sizeof(life);
    if (sysctlbyname("hw.acpi.battery.life", &life, &battery_len, NULL, 0) == 0) {
        info.battery_percentage_ = (uint32_t)life;
    } else {
        info.battery_percentage_ = 100;
    }

    int state = 0;
    battery_len = sizeof(state);
    if (sysctlbyname("hw.acpi.battery.state", &state, &battery_len, NULL, 0) == 0) {
        info.is_charging_ = (state == 2) ? 1 : 0; // State 2 = Charging
    }

    // 4. Get Uptime
    struct timespec ts;
    if (clock_gettime(CLOCK_UPTIME, &ts) == 0) {
        int hours = ts.tv_sec / 3600;
        int minutes = (ts.tv_sec % 3600) / 60;
        int seconds = ts.tv_sec % 60;
        std::snprintf(info.uptime_, sizeof(info.uptime_), "%02d:%02d:%02d", hours, minutes, seconds);
    }

    info.frame_count_ = frame_count_;
    info.gpu_temp_ = 0;  // no GPU temperature sensor is exposed (0 = unknown)

    return info;
}

bool SystemService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    if (msg.opcode_ == 0x01) { // GetSystemInfo
        shared::XBusMessage response = msg;
        shared::SystemInfo stats = getSystemStats();
        std::memcpy(response.payload_, &stats, sizeof(stats));
        
        std::span<const uint8_t> resp_span(reinterpret_cast<const uint8_t*>(&response), sizeof(response));
        (void)client->sendMessage(resp_span);
        return true;
    }
    return false;
}

} // namespace fbx::xserver
