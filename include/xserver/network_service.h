#pragma once

#include "shared/protocol.h"
#include <memory>
#include <vector>
#include <atomic>
#include <mutex>

namespace fbx::xserver {

class IpcSocket;

class NetworkService {
public:
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // `fresh`: ask wpa_supplicant now (it may take a moment: not on the event loop).
    static shared::NetworkStatus getStatus(bool fresh = false) noexcept;

private:
    static void scanBackground() noexcept;
    static void connect(const shared::WifiConnectRequest& req) noexcept;
    static void disconnect() noexcept;
    static void turnOff() noexcept;
    static void reconnect() noexcept;

    static std::vector<shared::WifiNetwork> scan_cache_;
    // Guards scan_cache_: written by the detached scanBackground() thread, read
    // by ListNetworks on the main event-loop thread.
    static std::mutex scan_mutex_;
    // A scan is running: another asked for meanwhile waits for its results.
    static std::atomic<bool> scanning_;
};

} // namespace fbx::xserver
