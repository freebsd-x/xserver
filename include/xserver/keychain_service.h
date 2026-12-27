#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <string>

namespace fbx::xserver {

// com.freebsdx.Keychain: the keychain (keychain_store.h) over XBus. All public methods are
// thread-safe.
class KeychainService {
public:
    static void init() noexcept;

    // Central dispatcher entry point — routes all KeychainOpcode messages.
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;

private:
    static void handle(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client);
    // IPC reply helpers
    static void sendStatus(IpcSocket* client, uint32_t tid,
                           bool success,
                           uint32_t item_count = 0) noexcept;
    static void sendItem(IpcSocket* client, uint32_t tid,
                         bool found,
                         const std::string& service,
                         const std::string& account,
                         const std::string& secret) noexcept;
    static void broadcastChanged() noexcept;
};

} // namespace fbx::xserver
