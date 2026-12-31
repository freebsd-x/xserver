#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>
#include <string>

namespace fbx::xserver {

// com.freebsdx.DnsConfig — resolver settings (primary/secondary/DoH) + cache
// flush. Distinct from com.freebsdx.DNS (mode toggle). GetConfig reports the
// persisted config (defaulting primary to the current resolv.conf nameserver);
// SetConfig validates, writes /etc/resolv.conf (the root helper does), and keeps them once
// that's done; one that couldn't be is told to the user, and nothing's changed. Then it acks
// and broadcasts ConfigChanged; Flush best-effort
// reloads the resolver cache (root → logged) + acks.
class DnsConfigService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    // Writes the computer's file: 0, or why not (runPrivilegedOp's). (Another one in a test.)
    static std::function<int(const std::string& body)> write_resolv_conf;
};

}  // namespace fbx::xserver
