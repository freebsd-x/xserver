#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>
#include <sys/types.h>

namespace fbx::xserver {

// com.freebsdx.Process — top processes by CPU (ListTop → paged ProcessPage) and
// Kill (SIGTERM/SIGKILL, uid-gated by the OS). Enumerated via sysctl KERN_PROC.
class ProcessService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    // What the processor, the disks and the network have done since the start.
    [[nodiscard]] static shared::SystemLoad load() noexcept;
    // `asker` asks a program's windows to close instead of its being told to end (true: one
    // asks the person first). Called on the loop.
    static void onEnd(std::function<bool(pid_t)> asker) noexcept { asker_ = std::move(asker); }

private:
    static inline std::function<bool(pid_t)> asker_;
};

}  // namespace fbx::xserver
