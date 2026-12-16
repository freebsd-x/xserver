#pragma once

#include "shared/protocol.h"
#include <memory>
#include <string>
#include <cstddef>

namespace fbx::xserver {

class IpcSocket;

class VpnService {
public:
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    static shared::VpnStatus getStatus(bool fresh = false) noexcept;

private:
    static void connectBackground(const char* iface) noexcept;
    static void disconnectBackground(const char* iface) noexcept;
    static std::string importConfig(const char* src_path, std::string& iface) noexcept;   // "" or why not
};

} // namespace fbx::xserver
