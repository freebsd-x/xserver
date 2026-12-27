#include "xserver/data_helper.h"
#include "shared/logger.h"
#include "xserver/calendar_due.h"
#include "xserver/config_service.h"
#include "xserver/helper_road.h"
#include "xserver/notification_service.h"
#include "xserver/peer_identity.h"
#include "xserver/reminder_service.h"
#include "xserver/spawn_util.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <vector>

namespace fbx::xserver {

namespace {

HelperRoad* g_road = nullptr;                             // (for good: other threads may flush as we end)
EventLoop*  g_loop = nullptr;
pid_t       g_pid  = -1;

UniqueFd startHelper() {
    int p[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p) != 0) return {};
    UniqueFd ours(p[0]), its(p[1]);
    if (const int up = ::fcntl(its.get(), F_DUPFD_CLOEXEC, 10); up >= 0) its = UniqueFd(up);   // (past those it's put at)
    (void)::fcntl(ours.get(), F_SETFL, O_NONBLOCK);
    spawn::Options o;
    o.third_fd  = its.get();
    o.new_group = true;                                   // (what ends the desktop's programs lets it finish writing)
    const auto path = spawn::firstExecutable({peer::ownDirectory() + "xdata"});
    g_pid = spawn::start(path, "xdata", {}, o);
    if (g_pid <= 0) {
        LOG_ERROR("The data helper ({}xdata) couldn't be started", peer::ownDirectory());
        return {};
    }
    LOG_INFO("The data helper runs ({})", g_pid);
    return ours;
}

// ── Calendar reminders ───────────────────────────────────────────────────────
// The clock is here: a stretch of time is done with once the helper has said what came due
// in it. If it ends before that, the one started next is asked again.

std::time_t g_reminded = 0;                               // up to then

void askForReminders() noexcept {
    const std::time_t now = std::time(nullptr);
    if (now <= g_reminded) {                              // (the clock was set back)
        if (g_reminded - now > 60) g_reminded = now;
        return;
    }
    if (now / 60 == g_reminded / 60) return;              // (they come due on the minute)
    g_road->askDue({std::max<std::time_t>(g_reminded, now - 7 * 24 * 3600), now});
}

void remind(std::time_t until, const std::vector<due::Due>& all) {
    g_reminded = until;
    for (const due::Due& d : all) {
        const auto notice = due::said(d);
        shared::NotificationPayload p{};
        p.timeout_ms_ = 10000;
        shared::personal::put(p.title_, notice.title);
        shared::personal::put(p.message_, notice.message);
        shared::personal::put(p.app_name_, "Calendar");
        NotificationService::post(p, "com.freebsdx.calendar", "event:" + std::to_string(d.event) + "@" + shared::personal::dayText(d.day));
    }
    if (!all.empty()) svc::broadcast<char>("com.freebsdx.Calendar", static_cast<uint32_t>(shared::CalendarOpcode::EventReminder), nullptr);
}

// Which reminders are done was a setting until 2026-12; it's kept beside the events now.
void handOverDone() noexcept try {
    const std::string was = ConfigService::get("reminder.done");
    if (was.empty()) return;
    const std::string to = ReminderService::doneFile();
    if (::access(to.c_str(), F_OK) != 0 && !userfiles::writeFileAtomic(to, was, 0600)) return;
    ConfigService::set("reminder.done", "");
} catch (const std::exception& e) {
    LOG_ERROR("The reminders that are done couldn't be moved: {}", e.what());
}

}  // namespace

void DataHelper::init(EventLoop* loop) noexcept {
    g_loop = loop;
    g_reminded = std::time(nullptr);
    handOverDone();
    g_road = new HelperRoad({"com.freebsdx.Notes", "com.freebsdx.WebData", "com.freebsdx.WakeOnLan", "com.freebsdx.CrashReporter",
                             "com.freebsdx.EnvVars", "com.freebsdx.SshKeys", "com.freebsdx.TextReplacement",
                             "com.freebsdx.Contacts", "com.freebsdx.Calendar", "com.freebsdx.Reminder"}, {
        .start     = startHelper,
        .watch     = [](int fd) { (void)g_loop->addFd(fd, [] { g_road->readable(); }); },
        .unwatch   = [](int fd) { g_loop->removeFd(fd); },
        .broadcast = [](const shared::XBusMessage& m) { BroadcastXBusMessage(m); },
        .tell      = [](svc::Told t) { svc::tell(std::move(t)); },
        // (What it adds to the calendar is marked as its own, and only that may it change.)
        .assistant = [](std::string_view service, const IpcSocket& c) {
            return service == "com.freebsdx.Calendar" && !c.isTrusted() && peer::isOneOf(c.fd(), {"assistant"});
        },
        .due       = [](HelperRoad::Span span, std::string text) { remind(static_cast<std::time_t>(span.until), due::read(text)); },
        .ended     = [] {
            // Whoever shows any of it asks for it again (which starts it again).
            svc::broadcast<char>("com.freebsdx.Notes", static_cast<uint32_t>(shared::NotesOpcode::NoteChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.WebData", static_cast<uint32_t>(shared::WebDataOpcode::Changed), nullptr);
            svc::broadcast<char>("com.freebsdx.EnvVars", static_cast<uint32_t>(shared::EnvVarOpcode::EnvChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.SshKeys", static_cast<uint32_t>(shared::SshKeyOpcode::KeysChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.TextReplacement", static_cast<uint32_t>(shared::TextReplacementOpcode::ShortcutsChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.Contacts", static_cast<uint32_t>(shared::ContactsOpcode::ContactChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.Calendar", static_cast<uint32_t>(shared::CalendarOpcode::Changed), nullptr);
            svc::broadcast<char>("com.freebsdx.Reminder", static_cast<uint32_t>(shared::ReminderOpcode::ReminderChanged), nullptr);
            if (g_pid <= 0) return;
            // It hung up: gone, or of no use. (Its number may be another's by now, if it was waited for.)
            if (::waitpid(g_pid, nullptr, WNOHANG) == 0) {
                (void)::kill(g_pid, SIGKILL);
                while (::waitpid(g_pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
            g_pid = -1;
        },
        .gave_up   = [] {
            LOG_ERROR("The data helper ended three times in a minute; not started again for a while");
            svc::tellUser("Desktop", "Your notes, calendar and contacts can't be reached", "Try again in a minute. If it goes on, restart the computer.");
        },
    });
}

void DataHelper::handleMessage(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept {
    if (g_road) g_road->ask(msg, client, std::move(fd));
}
void DataHelper::tick() noexcept {
    if (!g_road) return;
    g_road->tick();
    askForReminders();
}
void DataHelper::reread(const std::string& app) noexcept { if (g_road) g_road->reread(app); }
bool DataHelper::flush(int milliseconds) noexcept { return !g_road || g_road->flush(milliseconds); }

}  // namespace fbx::xserver
