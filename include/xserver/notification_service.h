#pragma once
// com.freebsdx.Notification — what programs tell the user. Each goes to the desktop alone
// (who writes to the user is nobody else's business), which shows it for a moment and keeps
// it in its list until it's cleared; the list is in the desktop folder's notifications.
// The Assistant may read the list and clear some, when the user asks it to (noticeMay).

#include "shared/protocol.h"
#include <memory>
#include <string>

namespace fbx::xserver {

class IpcSocket;

class NotificationService {
public:
    static void init() noexcept;
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;
    // One from the desktop itself, past mute and quiet hours as a client's. `opens`: the app
    // clicking it opens ("com.freebsdx.calendar"), and what there. Its id, or 0 if muted.
    static uint32_t post(shared::NotificationPayload payload, const std::string& opens = {}, const std::string& what = {}) noexcept;
    // Every second: what the services had to tell (xbus_reply.h's tellUser), in the desktop's language.
    static void sayTold() noexcept;
    // Now and then: those put off whose time has come, and what came during quiet time.
    static void tick() noexcept;
    // The Assistant (it may read the list and clear some: notice_book.h's noticeMay).
    // Tests set another.
    static bool (*isAssistant)(const IpcSocket& client);
};

}  // namespace fbx::xserver
