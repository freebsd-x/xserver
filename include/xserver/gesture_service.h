#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
namespace fbx::xserver {
// com.freebsdx.Gesture — persisted trackpad-gesture preferences.
class GestureService {
public:
    // What the input side asks for each gesture: 0 = gestures are off, else how far
    // a movement counts (1 = as made).
    [[nodiscard]] static float swipeScale() noexcept;
    [[nodiscard]] static float pinchScale() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};
}  // namespace fbx::xserver
