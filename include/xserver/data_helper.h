#pragma once
#include "shared/protocol.h"
#include "xserver/event_loop.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"

#include <memory>
#include <string>

namespace fbx::xserver {

// xdata, the program that keeps the person's own data (notes, contacts, the calendar, the
// Browser's bookmarks and history, ...), so that a mistake in reading a file of theirs can't
// take the desktop with it. The road to it: helper_road.h.
class DataHelper {
public:
    static void init(EventLoop* loop) noexcept;
    static void handleMessage(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept;
    static void tick() noexcept;                         // once a second; the calendar's reminders too
    static void reread(const std::string& app) noexcept; // its data was deleted
    static bool flush(int milliseconds) noexcept;        // everything asked for so far is on the disk
};

}  // namespace fbx::xserver
