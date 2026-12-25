#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.Recovery — the Recovery app's way to its root helper (xrecoverd), which
// xsessiond starts, on the recovery partition only. The app alone may call it (xbus_policy).
// On a worker: finding the installed system and checking a password take seconds.
class RecoveryService {
public:
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
