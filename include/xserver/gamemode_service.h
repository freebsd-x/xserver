#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.GameMode — persisted toggle (GetState / Set* → persist + broadcast).
// While it's on, notifications are kept for later and the screen doesn't dim, lock
// or sleep (main.cc asks isOn for both).
class GameModeService {
public:
    [[nodiscard]] static bool isOn() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
