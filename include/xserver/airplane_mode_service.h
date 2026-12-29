#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.AirplaneMode: Wi-Fi and Bluetooth off together, and what was on back on after.
// Its calls are answered on a worker (the radios take their time).
class AirplaneModeService {
public:
    // The radios. (Tests: made-up ones.)
    struct Radios {
        std::function<std::vector<std::string>()>           wifi;         // the Wi-Fi adapters that are up
        std::function<int(const std::string& name, bool on)> set_wifi;    // 0, or why not (runPrivilegedOp's)
        std::function<std::optional<bool>()>                bluetooth;    // on? nothing: there's none
        std::function<bool(bool on)>                        set_bluetooth;
    };
    static void init(Radios radios) noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
