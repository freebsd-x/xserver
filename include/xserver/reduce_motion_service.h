#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.ReduceMotion — persisted toggle (GetState / Set* → persist + broadcast).
class ReduceMotionService {
public:
    // The setting, which the accessibility panel's switch is too.
    [[nodiscard]] static bool enabled() noexcept;
    static void setEnabled(bool on) noexcept;   // persists, broadcasts StateChanged
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
