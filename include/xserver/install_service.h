#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.Install — the installer app's way to the root helper (xinstalld), which
// xsessiond starts, on the live stick only. The app alone may call it (xbus_policy).
// On a worker, one request after another: listing the disks runs a program.
class InstallService {
public:
    // Is FreeBSD-X being installed on this computer? (Its window asks how it goes, all the while.)
    [[nodiscard]] static bool going() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
