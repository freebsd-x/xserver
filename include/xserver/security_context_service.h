#pragma once
#include "xserver/ipc_socket.h"
#include "shared/protocol.h"
#include <memory>
#include <unordered_map>
#include <string>

namespace fbx::xserver {

// Per-surface security context stored for bridge clients
// (multiple surfaces share one IpcSocket, so we need per-surface overrides).
struct SurfaceSecurityContext {
    std::string app_id;
    std::string sandbox_engine;
    std::string instance_id;
    std::weak_ptr<IpcSocket> owner;   // who said so: no other client may, of this window
};

class SecurityContextService {
public:
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Whose window it is: what its client said of that window (the bridge, for each Wayland app),
    // else the client itself. Never with the marks the lists of apps are kept with.
    static std::string GetAppId(const IpcSocket& socket, uint32_t surface_id) noexcept;

    // A window has closed; a client has gone.
    static void OnSurfaceClosed(uint32_t surface_id) noexcept;
    static void OnClientDisconnected(const std::shared_ptr<IpcSocket>& client) noexcept;

private:
    // surface_id → context (bridge clients only; surface_id 0 is stored on IpcSocket directly)
    static std::unordered_map<uint32_t, SurfaceSecurityContext> surface_contexts_;
};

} // namespace fbx::xserver
