#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"

#include <memory>

namespace fbx::xserver {

// com.freebsdx.LocalAi (shared/protocol/local_ai.h): the AI on this computer, for the Assistant
// (local_ai.h does the work). SetUp waits for the person's answer on the desktop's own card.
class LocalAiService {
public:
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
    // The card's answer, for the request that's replayed next (AppSandboxService).
    static void answered(bool yes) noexcept;
    // And after that: an answer no one was there for any more isn't kept for the next to ask.
    static void answerOver() noexcept;
};

}  // namespace fbx::xserver
