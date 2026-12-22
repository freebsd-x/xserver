#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/permission_store.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.AppSandbox — backend for the per-app permission panel and the
// runtime permission enforcement in the dispatcher. Wraps a PermissionStore.
//   ListApps(page)     → AppSandboxPage (one app per page entry)
//   SetPermission(req) → grant/revoke a capability, persist, broadcast
//   PermsChanged       → broadcast so the shell re-fetches
class AppSandboxService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;

    // Enforcement hook for the dispatcher: may `app` use `cap`? Consulted for
    // sandboxed clients before a sensitive operation.
    static bool isAllowed(const std::string& app,
                          PermissionStore::Capability cap) noexcept;
    static bool decided(const std::string& app, PermissionStore::Capability cap) noexcept;
    // The hosts the user agreed `app` may fetch from, one a line (kept in the settings).
    static std::string allowedHosts(const std::string& app) noexcept;
    // The servers the user agreed `app` may connect to ("host:port", spaces between).
    static std::string allowedServers(const std::string& app) noexcept;

    // Record a grant/revoke, persist it and broadcast PermsChanged (also used
    // by com.freebsdx.AppPerms).
    static void setPermission(const std::string& app, PermissionStore::Capability cap,
                              bool allowed) noexcept;

    // Every decision about `app` undone (uninstalled with its data).
    static void forgetApp(const std::string& app) noexcept;

private:
    static void sendPage(IpcSocket* client, uint32_t tid, uint32_t page) noexcept;
    static PermissionStore& store() noexcept;
};

}  // namespace fbx::xserver
