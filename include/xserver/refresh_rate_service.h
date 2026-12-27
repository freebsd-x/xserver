#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.RefreshRate — the primary screen's refresh rate. A new one goes back
// by itself unless it's kept in time (protocol/display.h); only a kept one is saved.
class RefreshRateService {
public:
    struct Hooks {
        std::function<std::vector<uint32_t>()> rates;    // the screen's, now (another may be plugged in)
        std::function<uint32_t()>              current;
        std::function<bool(uint32_t)>          apply;    // whether the screen took it
    };
    // Applies the saved rate, where the screen has it.
    static void init(Hooks hooks) noexcept;
    // Once a second: goes back when nobody kept it.
    static void poll(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept;

    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
