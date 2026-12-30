#pragma once

#include <memory>
#include <mutex>
#include <vector>
#include <shared/protocol.h>
#include "xserver/ipc_socket.h"

namespace fbx {

using xserver::IpcSocket;

class MediaPlayerService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    // A player closed: the one heard before it, if it's still open, is the one the keys are
    // for, and the one shown; else nothing plays.
    static void onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept;
    // Called from the main input event loop when XF86 media keys are detected.
    // key: 0=play/pause, 1=stop, 2=next, 3=prev
    static void broadcastMediaKey(uint32_t key) noexcept;
    // The player's to pause, and nothing if it doesn't play (an earbud taken out).
    static void pause() noexcept;
    // Something plays, in any of the players that are open.
    [[nodiscard]] static bool playing() noexcept;

private:
    static std::mutex              mutex_;
    struct Player {
        std::weak_ptr<IpcSocket>  by;
        shared::MediaPlayerState  state;         // what it said last
    };
    static std::vector<Player>     players_;     // those open; the one heard last at the end
};

} // namespace fbx
