#pragma once

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Files (protocol/files.h) on worker threads: a slow drive holds up the
// one window that asked, not the desktop. One job at a time for each window.
class FilesService {
public:
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd) noexcept;
    // Its window is gone: its job stops, leaving nothing half done.
    static void onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept;
    // A job is under way.
    static bool busy() noexcept;
    // Whose job waits for the answer to a question (a name that's taken); null: none does.
    static std::shared_ptr<IpcSocket> asking() noexcept;
    // The desktop ends: every job does, waited for a moment.
    static void stopAll() noexcept;
};

}  // namespace fbx::xserver
