#pragma once

#include <cstdlib>

namespace fbx::xserver {

// The XBus socket this compositor serves: $XBUS_SOCKET (main() sets it to its own
// before starting anything), or the desktop's usual one.
inline const char* xbusSocket() noexcept {
    const char* env = std::getenv("XBUS_SOCKET");
    return env && *env ? env : "/tmp/freebsdx.sock";
}

}  // namespace fbx::xserver
