#pragma once

#include "shared/app_data.h"
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <string>

namespace fbx::xserver {

// com.freebsdx.Reminder — reminders of Calendar events (reminder_min > 0):
// overdue ones from the last day and those due in the next 7 days, soonest
// first, minus the ones marked done (kept beside the events).
class ReminderService {
public:
    // Which are done: numbers, as personal_parse.h's formatIdSet writes them. (Until 2026-12
    // that was a setting, "reminder.done"; the server hands it over once.)
    static std::string doneFile() { return shared::appdata::data("com.freebsdx.calendar", "reminders-done"); }
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
