#pragma once

#include "shared/protocol.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace fbx::xserver {

class IpcSocket;

// AppManagerService — install, uninstall, and enumerate .xapp bundles.
//
// Package format (.xpkg):
//   A gzip-compressed tar archive whose root contains exactly one .xapp
//   directory.  Created with:
//     tar -czf AppName-1.0.0.xpkg AppName.xapp/
//   Extracted with:
//     tar -xzf foo.xpkg -C <apps_dir>
//
// The service also accepts a bare .xapp directory path for local development
// installs (same behaviour as `xpkg install <dir>`).
//
// Install progress is broadcast to all connected clients as a series of
// AppInstallProgress messages (AppManagerOpcode::InstallProgress).
class AppManagerService {
public:
    // Directory that contains installed .xapp bundles.
    // Defaults to "./apps"; overridden at startup from main.cc.
    static void setAppsDir(const std::string& dir) noexcept;
    [[nodiscard]] static const std::string& appsDir() noexcept;

    // What the desktop's own services keep of the app `id` in memory, read again after
    // its data was deleted (Reset; Uninstall with its data): Notes', Calendar's…
    static void onReset(const std::string& id, std::function<void()> reread) noexcept;
    // The app closed (if it's open) and what it keeps deleted: its data and cache
    // folders, its settings; then what the services had of it read again. 0, or -errno.
    static int wipe(const std::string& id) noexcept;
    // How big a file, or a folder and all in it, is (0 if it isn't there).
    [[nodiscard]] static uint64_t bytesOf(const std::string& path) noexcept;

    // What the package at `path` (an .xpkg, or an .xapp folder) says it is and who signed it,
    // nothing of it unpacked to the disk. Install of that path then takes only what was seen here.
    [[nodiscard]] static shared::AppPackageInfo inspect(const std::string& path) noexcept;

    // Handle a com.freebsdx.AppManager XBus message.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Remote catalog operations.
    static shared::AppManagerCatalogState updateCatalog() noexcept;
    static shared::AppManagerRemotePage   listRemote(uint32_t page) noexcept;
    static shared::AppManagerRemotePage   searchRemote(const shared::AppManagerSearchRequest& req) noexcept;
    static void                           installRemote(const shared::AppManagerRemoteInstallRequest& req,
                                                        std::shared_ptr<IpcSocket> requester) noexcept;

private:
    // Broadcast a progress update to every connected client.
    static void broadcastProgress(const std::string& identifier,
                                  uint32_t percent,
                                  uint32_t status,        // 0=running,1=ok,2=err
                                  const std::string& message) noexcept;

    static inline std::string apps_dir_{"./apps"};
};

} // namespace fbx::xserver
