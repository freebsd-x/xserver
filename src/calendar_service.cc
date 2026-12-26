#include "xserver/calendar_service.h"
#include "xkit/translator.h"
#include "shared/app_data.h"
#include "xserver/contacts_service.h"
#include "xserver/notification_service.h"
#include "xserver/peer_identity.h"
#include "xserver/personal_formats.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <fcntl.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace fbx::xserver {

using svc::sendReply;

using namespace shared::personal;
using shared::CalendarOpcode;

std::mutex         CalendarService::mutex_;
std::vector<Event> CalendarService::events_;
bool               CalendarService::loaded_ = false;
uint32_t           CalendarService::next_id_ = 1;
std::string        CalendarService::path_;
bool (*CalendarService::isAssistant)(const IpcSocket&) = [](const IpcSocket& c) {
    return !c.isTrusted() && peer::isOneOf(c.fd(), {"assistant"});
};

namespace {

constexpr size_t kMostEvent = 2 * kMostDescription + 64 * 1024, kMostFile = 32 * 1024 * 1024;

std::string newUid() {
    char b[32];
    std::snprintf(b, sizeof(b), "%08x%08x%08x", ::arc4random(), ::arc4random(), ::arc4random());
    return b;
}

std::time_t timeOf(int day, int minute) {
    const Date d = dateOf(day);
    std::tm tm{};
    tm.tm_year = d.year - 1900;
    tm.tm_mon = d.month - 1;
    tm.tm_mday = d.day;
    tm.tm_hour = minute / 60;
    tm.tm_min = minute % 60;
    tm.tm_isdst = -1;
    return std::mktime(&tm);
}
int dayAt(std::time_t t) {
    std::tm tm{};
    ::localtime_r(&t, &tm);
    return dayOf(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

std::string converted(const std::string& text) {
    std::vector<Event> all;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        // id|year|month|day|hour|minute|end_hour|end_minute|reminder_min|all_day|title|description|location
        const auto f = safestore::oldFields(line);
        if (f.size() < 13) continue;
        const auto n = [&f](size_t i, long long most) { return static_cast<int>(intOr(f[i], 0, most, 0)); };
        if (!validDate(n(1, 9999), n(2, 12), n(3, 31))) continue;
        Event e;
        e.id = static_cast<uint32_t>(intOr(f[0], 1, UINT32_MAX - 1, 0));
        e.uid = newUid();
        e.day = dayOf(n(1, 9999), n(2, 12), n(3, 31));
        e.start = n(4, 23) * 60 + n(5, 59);
        e.end = n(6, 23) * 60 + n(7, 59);
        e.reminder = static_cast<int>(std::min<long long>(intOr(f[8], 0, 65535, 0), kMostReminder));
        e.all_day = f[9] == "1";
        e.title = f[10];
        e.notes = f[11];
        e.place = f[12];
        if (e.id) all.push_back(std::move(e));
    }
    return writeAll(all);
}

// What can be in an event to begin with, whoever sent it.
void tidy(Event& e) {
    if (e.repeat == Repeat::Never) {
        e.every = 1;
        e.weekdays = 0;
        e.nth = 0;
        e.until = kNoDay;
        e.skipped.clear();
    } else if (e.until != kNoDay) e.until = std::max(e.until, e.day);
    e.birthday = false;
    if (e.reminder) e.remind_at_start = false;      // (one reminder an event)
    e.by_assistant = false;                         // (the compositor's to say, below)
}

}  // namespace

void CalendarService::load() {
    if (loaded_) return;
    loaded_ = true;
    const std::string path = fbx::shared::appdata::data("com.freebsdx.calendar", "calendar");
    const auto text = safestore::load(path, userfiles::homeDir() + "/.freebsdx-calendar", converted);
    path_ = text ? path : "";
    for (const Fields& f : readRecords(text.value_or(""))) {
        Event e = eventFrom(f);
        if (e.day == kNoDay) { LOG_ERROR("Calendar: \"{}\" has no day", e.title); continue; }
        next_id_ = std::max(next_id_, e.id + 1);
        events_.push_back(std::move(e));
    }
    for (Event& e : events_) if (!e.id) e.id = next_id_++;
}

void CalendarService::init() noexcept try {
    std::lock_guard lk(mutex_);
    events_.clear();
    next_id_ = 1;
    loaded_ = false;
    load();
    LOG_INFO("CalendarService: ready ({} events)", events_.size());
} catch (const std::exception& e) {
    LOG_ERROR("Calendar: {}", e.what());
}

std::vector<CalendarService::OnDay> CalendarService::on(const std::vector<Event>& events, int from, int to) {
    std::vector<OnDay> out;
    for (const Event& e : events) for (const int d : occurrences(e, from, to)) out.push_back({d, &e});
    std::stable_sort(out.begin(), out.end(), [](const OnDay& a, const OnDay& b) {
        const auto key = [](const OnDay& o) { return std::pair{o.day, o.event->all_day ? -1 : o.event->start}; };
        return key(a) < key(b);
    });
    return out;
}

// Change the event, or (`to` null) delete it. False if there's no such event on such a day.
bool CalendarService::change(const shared::CalendarChange& c, const Event* to, uint32_t& id) {
    const auto it = std::find_if(events_.begin(), events_.end(), [&](const Event& e) { return e.id == c.id_; });
    if (it == events_.end()) return false;
    id = it->id;
    if (c.only_day_ && it->repeat != Repeat::Never) {
        if (occurrences(*it, c.day_, c.day_).empty()) return false;
        it->skipped.insert(std::upper_bound(it->skipped.begin(), it->skipped.end(), c.day_), c.day_);
        const bool none_left = it->until != kNoDay && it->until - it->day < 4000 && occurrences(*it, it->day, it->until).empty();
        if (none_left) events_.erase(it);
        if (to) {
            Event one = *to;
            one.repeat = Repeat::Never;
            tidy(one);
            one.by_assistant = it->by_assistant;
            one.id = id = next_id_++;
            one.uid = newUid();
            events_.push_back(std::move(one));
        }
        return true;
    }
    if (!to) {
        events_.erase(it);
        return true;
    }
    Event e = *to;
    e.id = it->id;
    e.uid = it->uid;
    e.other = it->other;
    if (it->repeat != Repeat::Never) {
        // Seen on one of its days and put on another: they all go as much later, or earlier.
        const int by = e.day - c.day_;
        e.day = it->day;
        if (by) moveSeries(e, by);
    }
    tidy(e);
    e.by_assistant = it->by_assistant;
    *it = std::move(e);
    return true;
}

shared::CalendarImportResult CalendarService::import(std::string_view file) {
    formats::Ics ics = formats::readIcs(file);
    for (Event& e : ics.events) {
        const auto it = std::find_if(events_.begin(), events_.end(), [&](const Event& o) {
            if (!e.uid.empty()) return o.uid == e.uid;
            Event x = e;
            x.id = o.id;
            x.uid = o.uid;
            return fieldsOf(x) == fieldsOf(o);
        });
        if (it != events_.end()) {                      // the same one again: not twice
            e.id = it->id;
            e.uid = it->uid;
            *it = std::move(e);
            continue;
        }
        e.id = next_id_++;
        if (e.uid.empty()) e.uid = newUid();
        events_.push_back(std::move(e));
    }
    return {static_cast<uint32_t>(ics.events.size()), ics.simplified, {}};
}

// Write it all, answer once it's on the disk, and tell those who show it.
void CalendarService::save(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, shared::CalendarSaved done) {
    const auto answer = [msg, client, done](bool ok) {
        sendReply(client, msg, shared::CalendarSaved{done.id_, ok ? 1u : 0u, {}}, -1, 25);
    };
    if (path_.empty()) answer(false);
    else safestore::write(path_, writeAll(events_), answer);
    svc::broadcast<char>("com.freebsdx.Calendar", static_cast<uint32_t>(CalendarOpcode::Changed), nullptr);
}

bool CalendarService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, int fd) noexcept try {
    if (std::strncmp(msg.service_name_, "com.freebsdx.Calendar", sizeof(msg.service_name_)) != 0) return false;

    std::lock_guard lk(mutex_);
    load();
    const auto eventIn = [&]() -> std::optional<Event> {
        const auto records = readRecords(fromShared(fd, kMostEvent).value_or(""));
        if (records.size() != 1) return std::nullopt;
        Event e = eventFrom(records[0]);
        if (e.day == kNoDay) return std::nullopt;
        return e;
    };

    switch (static_cast<CalendarOpcode>(msg.opcode_)) {
    case CalendarOpcode::AddEvent: {
        Event e;
        if (fd >= 0) {
            auto sent = eventIn();
            if (!sent) { sendReply(client, msg, shared::CalendarSaved{}); break; }
            e = std::move(*sent);
        } else {
            shared::CalendarEvent c{};
            std::memcpy(&c, msg.payload_, sizeof(c));
            if (!validDate(c.year_, c.month_, c.day_)) { sendReply(client, msg, shared::CalendarSaved{}); break; }
            e.day = dayOf(c.year_, c.month_, c.day_);
            e.start = std::min<int>(c.hour_, 23) * 60 + std::min<int>(c.minute_, 59);
            e.end = std::min<int>(c.end_hour_, 23) * 60 + std::min<int>(c.end_minute_, 59);
            e.reminder = std::min<int>(c.reminder_min_, kMostReminder);
            e.remind_at_start = !e.reminder && (c.flags_ & shared::kCalendarRemindAtStart);
            e.all_day = c.all_day_ != 0;
            e.title.assign(c.title_, ::strnlen(c.title_, sizeof(c.title_)));
            e.notes.assign(c.description_, ::strnlen(c.description_, sizeof(c.description_)));
            e.place.assign(c.location_, ::strnlen(c.location_, sizeof(c.location_)));
        }
        tidy(e);
        e.by_assistant = isAssistant(*client);
        const uint32_t id = e.id = next_id_++;
        e.uid = newUid();
        events_.push_back(std::move(e));
        save(msg, client, {id, 0, {}});
        break;
    }
    case CalendarOpcode::UpdateEvent:
    case CalendarOpcode::DeleteEvent: {
        shared::CalendarChange c{};
        std::memcpy(&c, msg.payload_, sizeof(c));
        const bool update = msg.opcode_ == static_cast<uint32_t>(CalendarOpcode::UpdateEvent);
        auto to = update ? eventIn() : std::nullopt;
        uint32_t id = 0;
        // The Assistant changes and deletes only what it added, and a change is a move:
        // the day, start and end it sends; the rest (title, notes, place, reminder, how
        // it repeats …) stays as it was, since it sees them only cut short. A repeating
        // one moves as Calendar's would: that day alone (only_day_) or the whole series.
        if (isAssistant(*client)) {
            const auto it = std::find_if(events_.begin(), events_.end(), [&](const Event& e) { return e.id == c.id_; });
            if (it == events_.end() || !it->by_assistant) {
                sendReply(client, msg, shared::CalendarSaved{});
                break;
            }
            if (to) {
                Event moved = *it;
                moved.day = to->day;
                moved.start = to->start;
                moved.end = to->end;
                to = std::move(moved);
            }
        }
        if ((update && !to) || !change(c, to ? &*to : nullptr, id)) sendReply(client, msg, shared::CalendarSaved{});
        else save(msg, client, {id, 0, {}});
        break;
    }
    case CalendarOpcode::EventsIn: {
        shared::CalendarDays days{};
        std::memcpy(&days, msg.payload_, sizeof(days));
        const int from = std::clamp(days.from_, dayOf(1, 1, 1), dayOf(9998, 1, 1)), to = std::clamp(days.to_, from, from + 400);
        std::vector<Event> all = events_;
        for (Event& e : ContactsService::birthdays()) all.push_back(std::move(e));
        std::vector<Fields> records;
        for (const auto& [day, e] : on(all, from, to)) {
            records.push_back(fieldsOf(*e));
            records.back().emplace_back("on", dayText(day));
        }
        const UniqueFd with = toShared(writeRecords(records));
        sendReply(client, msg, shared::CalendarSaved{static_cast<uint32_t>(records.size()), with.isValid() ? 1u : 0u, {}}, with.get());
        break;
    }
    case CalendarOpcode::ListEvents: {
        shared::CalendarListRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const int year = req.year_ ? std::clamp<int>(req.year_, 1, 9998) : dateOf(dayAt(std::time(nullptr))).year;
        const int month = std::min<int>(req.month_, 12);
        const int from = dayOf(year, month ? month : 1, 1), to = month ? from + daysIn(year, month) - 1 : dayOf(year, 12, 31);
        std::vector<Event> birthdays;
        if (client->isTrusted()) birthdays = ContactsService::birthdays();   // (for other apps, people are Contacts' business)
        std::vector<Event> all = events_;
        for (Event& e : birthdays) all.push_back(std::move(e));
        const auto list = on(all, from, to);

        shared::CalendarEventPage page{};
        page.page_ = req.page_;
        page.total_ = static_cast<uint32_t>(list.size());
        if (req.page_ < list.size()) {
            const Event& e = *list[req.page_].event;
            const Date d = dateOf(list[req.page_].day);
            page.valid_ = 1;
            page.event_id_ = e.birthday ? 0 : e.id;
            page.year_ = static_cast<uint16_t>(d.year);
            page.month_ = static_cast<uint8_t>(d.month);
            page.day_ = static_cast<uint8_t>(d.day);
            page.hour_ = static_cast<uint8_t>(e.start / 60);
            page.minute_ = static_cast<uint8_t>(e.start % 60);
            page.end_hour_ = static_cast<uint8_t>(e.end / 60);
            page.end_minute_ = static_cast<uint8_t>(e.end % 60);
            page.reminder_min_ = static_cast<uint16_t>(e.reminder);
            page.all_day_ = e.all_day;
            page.flags_ = static_cast<uint8_t>((e.remind_at_start ? shared::kCalendarRemindAtStart : 0) |
                                               (e.by_assistant ? shared::kCalendarByAssistant : 0) |
                                               (e.repeat != Repeat::Never ? shared::kCalendarRepeats : 0));
            put(page.title_, e.title);
            put(page.repeat_, repeatText(e));
            put(page.description_, e.notes);
            put(page.location_, e.place);
        }
        shared::XBusMessage as_page = msg;
        as_page.opcode_ = static_cast<uint32_t>(CalendarOpcode::EventPage);
        sendReply(client, as_page, page);
        break;
    }
    case CalendarOpcode::ImportIcs: {
        // A file the user picked or dropped comes open; a path only as the app was started with it.
        UniqueFd opened;
        if (fd < 0) {
            shared::CalendarImportRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            opened = UniqueFd(::open(std::string(req.path_, ::strnlen(req.path_, sizeof(req.path_))).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
            fd = opened.get();
        }
        const auto result = import(fromShared(fd, kMostFile).value_or(""));
        // (CalendarImportResult says how many; that they're saved goes without saying, or is in the log.)
        if (result.imported_ && !path_.empty()) safestore::write(path_, writeAll(events_));
        sendReply(client, msg, result);
        if (result.imported_) {
            svc::broadcast<char>("com.freebsdx.Calendar", static_cast<uint32_t>(CalendarOpcode::Changed), nullptr);
        }
        break;
    }
    case CalendarOpcode::ExportIcs: {
        const UniqueFd with = toShared(formats::writeIcs(events_));
        sendReply(client, msg, shared::CalendarSaved{static_cast<uint32_t>(events_.size()), with.isValid() ? 1u : 0u, {}}, with.get());
        break;
    }
    default:
        break;
    }
    return true;
} catch (const std::exception& e) {
    LOG_ERROR("Calendar: {}", e.what());
    return true;
}

// ── Reminders ───────────────────────────────────────────────────────────────

std::vector<CalendarService::Notice> CalendarService::dueBetween(std::time_t since, std::time_t now) noexcept try {
    std::vector<Notice> out;
    std::lock_guard lk(mutex_);
    load();
    const int today = dayAt(now);
    for (const Event& e : events_) {
        if (!reminds(e)) continue;
        const int ahead = e.reminder / 1440 + 1;
        for (const int d : occurrences(e, dayAt(since) - 1, today + ahead)) {
            const std::time_t start = timeOf(d, e.all_day ? 0 : e.start), due = start - static_cast<std::time_t>(e.reminder) * 60;
            if (due <= since || due > now) continue;
            const std::time_t end = e.all_day ? timeOf(d + 1, 0) : timeOf(d + (e.end < e.start), e.end);
            if (end < now && start < now) continue;             // (the computer slept through it)
            const long long minutes = (start - now + 30) / 60;
            const std::string when = minutes <= 0 ? xkit::tr("Now") : minutes == 1 ? xkit::tr("In a minute") : minutes < 120 ? xkit::trf("In {0} minutes", {std::to_string(minutes)})
                                   : d == today ? xkit::tr("Today") : d == today + 1 ? xkit::tr("Tomorrow") : dayText(d);
            char clock[16] = "";
            if (!e.all_day) std::snprintf(clock, sizeof(clock), "%02d:%02d", e.start / 60, e.start % 60);
            out.push_back({when + ": " + e.title, (e.all_day ? xkit::tr("All day") : std::string(clock)) + (e.place.empty() ? "" : " · " + e.place), e.id, d});
        }
    }
    return out;
} catch (...) {
    return {};
}

void CalendarService::pollReminders() noexcept {
    static std::time_t last = std::time(nullptr);
    const std::time_t now = std::time(nullptr);
    if (now <= last) {                                          // (the clock was set back)
        if (last - now > 60) last = now;
        return;
    }
    const auto due = dueBetween(std::max(last, now - 7 * 24 * 3600), now);
    last = now;
    for (const Notice& n : due) {
        shared::NotificationPayload p{};
        p.timeout_ms_ = 10000;
        put(p.title_, n.title);
        put(p.message_, n.message);
        put(p.app_name_, "Calendar");
        NotificationService::post(p, "com.freebsdx.calendar", "event:" + std::to_string(n.event) + "@" + dayText(n.day));
    }
    if (due.empty()) return;
    svc::broadcast<char>("com.freebsdx.Calendar", static_cast<uint32_t>(CalendarOpcode::EventReminder), nullptr);
}

std::vector<CalendarService::ReminderInfo> CalendarService::reminders(std::time_t now) noexcept try {
    std::lock_guard lk(mutex_);
    load();
    std::vector<ReminderInfo> out;
    for (const Event& e : events_) {
        if (!reminds(e)) continue;
        // (One that doesn't repeat is always there: "done" is remembered as long as it is.)
        const bool again = e.repeat != Repeat::Never;
        for (const int d : again ? occurrences(e, dayAt(now) - 2, dayAt(now) + 8 + e.reminder / 1440) : std::vector<int>{e.day}) {
            const std::time_t start = timeOf(d, e.all_day ? 0 : e.start);
            if (start == static_cast<std::time_t>(-1)) continue;
            uint32_t key = e.id;
            if (again) key = 0x80000000u | ((e.id * 2654435761u ^ static_cast<uint32_t>(d) * 40503u) & 0x7fffffffu);
            out.push_back({key, e.id, e.title, start, start - static_cast<std::time_t>(e.reminder) * 60});
        }
    }
    return out;
} catch (...) {
    return {};
}

}  // namespace fbx::xserver
