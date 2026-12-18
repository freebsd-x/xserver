#pragma once

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {
    class IpcSocket;
}

namespace fbx::xserver {

class UpdateService {
public:
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;
    // A headless desktop (tests) doesn't ask the computer's pkg: none are pending,
    // or FBX_PKG_UPDATES of them. (The real count made tests post a notice.)
    static void withoutPkg() noexcept;
};

} // namespace fbx::xserver
