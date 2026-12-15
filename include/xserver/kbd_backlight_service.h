#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.KeyboardBacklight — the light under the keys, through its
// backlight(9) device. Computers without one (or without its driver) say so in
// available_, and the shell doesn't offer it. GetState/SetEnabled/SetBrightness ack
// with the state and broadcast StateChanged; the choice is kept.
class KbdBacklightService {
public:
    static void init() noexcept;   // as it was left last time
    static void setSilent() noexcept;   // no keyboard light (headless runs, tests)
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
