#include "xserver/reminder_service.h"
#include "shared/app_data.h"
#include "shared/logger.h"
#include "xserver/calendar_service.h"
#include "xserver/personal_parse.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"

#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fbx::xserver {

std::string ReminderService::doneFile() { return shared::appdata::data("com.freebsdx.calendar", "reminders-done"); }

namespace {

using namespace svc;

std::set<uint32_t> doneOnes() { return personal::parseIdSet(userfiles::readFile(ReminderService::doneFile()).value_or("")); }
bool keepDone(const std::set<uint32_t>& done) { return userfiles::writeFileAtomic(ReminderService::doneFile(), personal::formatIdSet(done), 0600); }

std::vector<personal::Reminder> currentReminders() {
    std::vector<personal::Reminder> all;
    std::set<uint32_t> live;
    std::map<uint32_t, uint32_t> event_of;
    const std::time_t now = std::time(nullptr);
    for (auto& r : CalendarService::reminders(now)) {
        live.insert(r.key);
        event_of[r.key] = r.event_id;
        all.push_back({r.key, std::move(r.title), r.start, r.due});
    }
    // Forget "done" marks for events that no longer exist.
    auto done = doneOnes();
    std::set<uint32_t> kept;
    for (uint32_t id : done) if (live.count(id)) kept.insert(id);
    if (kept != done) (void)keepDone(kept);
    // Of an event that repeats, only the next time is still to come.
    auto out = personal::selectReminders(std::move(all), now, kept);
    std::set<uint32_t> coming;
    std::erase_if(out, [&](const personal::Reminder& r) { return r.due > now && !coming.insert(event_of[r.event_id]).second; });
    return out;
}

}  // namespace

void ReminderService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ReminderOpcode;
    constexpr const char* kName = "com.freebsdx.Reminder";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListReminders: {
        auto rs = currentReminders();
        uint32_t page = readPage(msg);
        shared::ReminderPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(rs.size());
        if (page < rs.size()) {
            const auto& r = rs[page];
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < rs.size() ? 1u : 0u;
            std::strncpy(pg.id_, personal::reminderWireId(r.event_id).c_str(), sizeof(pg.id_) - 1);
            std::strncpy(pg.title_, r.title.c_str(), sizeof(pg.title_) - 1);
            std::tm tm{};
            localtime_r(&r.due, &tm);
            std::strftime(pg.due_, sizeof(pg.due_), "%Y-%m-%d %H:%M", &tm);
            pg.overdue_ = r.due <= std::time(nullptr) ? 1u : 0u;
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::CompleteReminder: {
        shared::ReminderActionRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.id_[sizeof(req.id_) - 1] = '\0';
        uint32_t id = 0;
        bool ok = personal::parseReminderWireId(req.id_, id);
        if (ok) {
            auto done = doneOnes();
            done.insert(id);
            ok = keepDone(done);
            if (!ok) svc::tellUser("Calendar", "The reminder wasn't marked as done", "Couldn't be saved. Is the disk full?");
        } else {
            LOG_WARN("ReminderService: bad reminder id '{}'", req.id_);
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::ReminderChanged), nullptr);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
