#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.FileSync — Syncthing folders, when Syncthing is set up: the
// folders in its config.xml with live state/progress from its REST API (curl,
// X-API-Key from the config). Pause/Resume patch the folder through the API.
// No Syncthing → empty list.
class FileSyncService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
