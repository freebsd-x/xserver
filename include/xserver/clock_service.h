#pragma once
// com.freebsdx.Clock — alarms and timers (protocol/clock.h; the rules: clock_rules.h), kept
// in the Clock's data folder (shared/app_data.h). All on the event loop. They ring whatever Do Not Disturb says: that's
// what they're for.

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

class ClockService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
    static void tick() noexcept;        // each second
};

}  // namespace fbx::xserver
