#pragma once
#include "shared/personal_data.h"
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.Calendar — the user's events. On disk: the Calendar data folder (shared/app_data.h).
// (Until 2026 it was ~/.freebsdx-calendar, read once and left there.)
class CalendarService {
public:
    static void init() noexcept;

    // Called from xbus_dispatcher; returns true if message was handled.
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, int fd = -1) noexcept;

    // Once a second, on the event loop: a notice for each reminder that has come due.
    static void pollReminders() noexcept;
    // Those of the notices that came due after `since`, until `now`, for events not over yet.
    struct Notice { std::string title, message; uint32_t event = 0; int day = 0; };
    static std::vector<Notice> dueBetween(std::time_t since, std::time_t now) noexcept;

    // For com.freebsdx.Reminder: the reminders from a day ago until a week from now,
    // in local time. One that comes again has another `key` each time.
    struct ReminderInfo {
        uint32_t    key;
        uint32_t    event_id;
        std::string title;
        std::time_t start;
        std::time_t due;
    };
    static std::vector<ReminderInfo> reminders(std::time_t now) noexcept;

    // Whether the one calling is the built-in Assistant: what it adds is marked as its own,
    // and only those it may delete. (A test puts its own in.)
    static bool (*isAssistant)(const IpcSocket& client);

private:
    using Event = shared::personal::Event;
    struct OnDay { int day; const Event* event; };

    static void load();
    static std::vector<OnDay> on(const std::vector<Event>& events, int from, int to);
    static bool change(const shared::CalendarChange& c, const Event* to, uint32_t& id);
    static shared::CalendarImportResult import(std::string_view file);
    static void save(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, shared::CalendarSaved done);

    static std::mutex         mutex_;
    static std::vector<Event> events_;
    static bool               loaded_;
    static uint32_t           next_id_;
    static std::string        path_;            // "" if it can't be read: nothing is saved then
};

}  // namespace fbx::xserver
