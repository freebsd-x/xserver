// com.freebsdx.Notes, Contacts and Calendar over a socket, in a home folder of their own:
// what's saved, what's read of earlier versions' files, and when reminders come.
#include "xserver/calendar_due.h"
#include "xserver/calendar_service.h"
#include "xkit/translator.h"
#include "xserver/contacts_service.h"
#include "xserver/notes_service.h"
#include "xserver/personal_formats.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"

#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx;
using namespace fbx::shared;
using namespace fbx::shared::personal;
using namespace fbx::xserver;
namespace fs = std::filesystem;

namespace {
int g_changed = 0;
}  // namespace

namespace fbx::xserver {
void BroadcastXBusMessage(const XBusMessage&) { ++g_changed; }
}  // namespace fbx::xserver

namespace {

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
void spill(const std::string& path, const std::string& text) { std::ofstream(path) << text; }

// What came due, as the desktop says it: by the way it goes from the helper to the server.
std::vector<due::Notice> come(std::time_t since, std::time_t now) {
    std::vector<due::Notice> out;
    for (const auto& d : due::read(due::write(CalendarService::dueBetween(since, now)))) out.push_back(due::said(d));
    return out;
}

struct OwnData : ::testing::Test {
    std::string home;
    std::shared_ptr<IpcSocket> server;
    std::unique_ptr<IpcSocket> app;
    std::string came;                     // the shared memory of the last answer

    void SetUp() override {
        char dir[] = "/tmp/own-data-XXXXXX";
        ASSERT_NE(::mkdtemp(dir), nullptr);
        home = dir;
        ::setenv("HOME", dir, 1);
        g_changed = 0;
        int p[2];
        ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p));
        ::fcntl(p[0], F_SETFL, O_NONBLOCK);
        server = std::make_shared<IpcSocket>(UniqueFd(p[0]));
        app = std::make_unique<IpcSocket>(UniqueFd(p[1]));
    }
    void TearDown() override {
        EXPECT_TRUE(safestore::flush(5000));
        ASSERT_EQ(home.rfind("/tmp/own-data-", 0), 0u);
        fs::permissions(home, fs::perms::owner_all);
        if (fs::exists(home + "/.local/share/freebsdx/com.freebsdx.notes/notes")) fs::permissions(home + "/.local/share/freebsdx/com.freebsdx.notes/notes", fs::perms::owner_all);
        fs::remove_all(home);
    }
    void restart() {
        ASSERT_TRUE(safestore::flush(5000));
        NotesService::init();
        ContactsService::init();
        CalendarService::init();
    }

    template <typename Answer, typename Op, typename T>
    Answer ask(const char* service, Op op, const T& payload, const std::string& with = {}) {
        XBusMessage m{};
        m.magic_ = XBUS_MAGIC;
        m.transaction_id_ = 9;
        m.opcode_ = static_cast<uint32_t>(op);
        std::strncpy(m.service_name_, service, sizeof(m.service_name_) - 1);
        std::memcpy(m.payload_, &payload, sizeof(payload));
        UniqueFd fd;
        if (!with.empty()) fd = toShared(with);
        if (std::strcmp(service, "com.freebsdx.Notes") == 0) NotesService::handleMessage(m, server, fd.get());
        else if (std::strcmp(service, "com.freebsdx.Contacts") == 0) ContactsService::handleMessage(m, server, fd.get());
        else CalendarService::ProcessMessage(server, m, fd.get());
        Answer a{};
        came.clear();
        pollfd f{app->fd(), POLLIN, 0};
        if (::poll(&f, 1, 5000) <= 0) { ADD_FAILURE() << "no answer"; return a; }
        auto r = app->receiveMessage();
        if (!r || r->first.size() < sizeof(XBusMessage)) { ADD_FAILURE() << "no message"; return a; }
        std::memcpy(&m, r->first.data(), sizeof(m));
        EXPECT_EQ(m.transaction_id_, 9u);
        std::memcpy(&a, m.payload_, sizeof(a));
        if (r->second) came = fromShared(r->second.get(), 100 << 20).value_or("");
        return a;
    }
    template <typename T = uint32_t>
    NotesStatusResponse notes(NotesOpcode op, const T& p = {}, const std::string& with = {}) { return ask<NotesStatusResponse>("com.freebsdx.Notes", op, p, with); }
    template <typename T = uint32_t>
    ContactsStatusResponse people(ContactsOpcode op, const T& p = {}, const std::string& with = {}) { return ask<ContactsStatusResponse>("com.freebsdx.Contacts", op, p, with); }
    template <typename T = uint32_t>
    CalendarSaved events(CalendarOpcode op, const T& p = {}, const std::string& with = {}) { return ask<CalendarSaved>("com.freebsdx.Calendar", op, p, with); }

    Note note(uint32_t id) {
        const auto r = notes(NotesOpcode::Get, id);
        return r.success_ ? noteFrom(readRecords(came).at(0)) : Note{};
    }
    std::vector<Note> listed(const std::string& words = {}) {
        NotesSearchRequest q{};
        std::strncpy(q.query_, words.c_str(), sizeof(q.query_) - 1);
        notes(NotesOpcode::ListAll, q);
        std::vector<Note> out;
        for (const Fields& f : readRecords(came)) out.push_back(noteFrom(f));
        return out;
    }
    // "12-16 Title" for each, in order.
    std::string shown(int from, int to) {
        events(CalendarOpcode::EventsIn, CalendarDays{from, to, {}});
        std::string s;
        for (const Fields& f : readRecords(came)) {
            const Event e = eventFrom(f);
            s += (s.empty() ? "" : ", ") + e.other.back().second.substr(5) + " " + e.title;
        }
        return s;
    }
    uint32_t add(const Event& e) {
        const auto r = events(CalendarOpcode::AddEvent, 0u, writeAll<Event>({e}));
        EXPECT_EQ(r.ok_, 1u);
        return r.id_;
    }
};

Event weekly(const char* title, int day) {
    Event e;
    e.title = title;
    e.day = day;
    e.repeat = Repeat::Weekly;
    return e;
}
const int kDec1 = dayOf(2026, 12, 1), kDec31 = dayOf(2026, 12, 31);

}  // namespace

// ── Notes ───────────────────────────────────────────────────────────────────

TEST_F(OwnData, ALongNoteIsKeptWhole) {
    restart();
    Note n;
    n.title = "Long";
    n.body = "first line\n";
    while (n.body.size() < kMostNote - 100) n.body += "한글 and \\ more | text\n";
    n.body += "needle in it\nend";
    const auto r = notes(NotesOpcode::Add, 0u, writeAll<Note>({n}));
    ASSERT_EQ(r.success_, 1u);
    // It's on the disk when that's said.
    EXPECT_EQ(noteFrom(readRecords(slurp(home + "/.local/share/freebsdx/com.freebsdx.notes/notes/" + std::to_string(r.id_) + ".note")).at(0)).body, n.body);
    EXPECT_EQ(note(r.id_).body, n.body);
    restart();
    EXPECT_EQ(note(r.id_).body, n.body);
    ASSERT_EQ(listed("NEEDLE").size(), 1u);
    EXPECT_EQ(listed("NEEDLE")[0].body, "needle in it");
    EXPECT_EQ(listed()[0].body, "first line");
    EXPECT_TRUE(listed("nowhere").empty());
}

TEST_F(OwnData, NotesChangeAndGo) {
    restart();
    const uint32_t a = notes(NotesOpcode::Add, 0u, std::string("+\ntitle=A\nbody=a\n")).id_;
    const uint32_t b = notes(NotesOpcode::Add, 0u, std::string("+\ntitle=B\nbody=b\n")).id_;
    const int before = g_changed;
    Note n = note(a);
    n.body = "changed";
    EXPECT_EQ(notes(NotesOpcode::Update, 0u, writeAll<Note>({n})).success_, 1u);
    EXPECT_EQ(g_changed, before + 1);
    EXPECT_EQ(notes(NotesOpcode::Pin, a).success_, 1u);
    EXPECT_EQ(listed()[0].id, a);
    EXPECT_EQ(notes(NotesOpcode::Delete, b).success_, 1u);
    EXPECT_EQ(notes(NotesOpcode::Delete, b).success_, 0u);
    // A note that's gone isn't made again, and a short message can't cut a long note.
    n.id = b;
    EXPECT_EQ(notes(NotesOpcode::Update, 0u, writeAll<Note>({n})).id_, 0u);
    NoteEntry old{};
    old.id_ = a;
    EXPECT_EQ(notes(NotesOpcode::Update, old).success_, 0u);
    restart();
    ASSERT_EQ(listed().size(), 1u);
    EXPECT_EQ(note(a).body, "changed");
    EXPECT_TRUE(note(a).pinned);
}

TEST_F(OwnData, EarlierNotesAreConvertedAndLeft) {
    const std::string old = "# FreeBSD-X Notes v1\n3|100|200|1|2|Title \\| x|line\\nline \\\\ 2\n9|1|2|0|0||b\nbroken\n";
    spill(home + "/.freebsdx-notes", old);
    restart();
    ASSERT_EQ(listed().size(), 2u);
    EXPECT_EQ(note(3).title, "Title | x");
    EXPECT_EQ(note(3).body, "line\nline \\ 2");
    EXPECT_EQ(note(3).modified, 200u);
    EXPECT_TRUE(note(3).pinned);
    EXPECT_EQ(notes(NotesOpcode::Delete, 3u).success_, 1u);
    EXPECT_EQ(slurp(home + "/.freebsdx-notes"), old);
    restart();                                              // (and not converted a second time)
    EXPECT_EQ(listed().size(), 1u);
    EXPECT_EQ(notes(NotesOpcode::Add, 0u, std::string("+\ntitle=new\n")).id_, 10u);
}

TEST_F(OwnData, WhatCantBeReadIsntWrittenOver) {
    if (::getuid() == 0) GTEST_SKIP();
    fs::create_directories(home + "/.local/share/freebsdx/com.freebsdx.contacts");
    spill(home + "/.local/share/freebsdx/com.freebsdx.contacts/contacts", "+\nid=1\nfirst=Kept\n");
    ::chmod((home + "/.local/share/freebsdx/com.freebsdx.contacts/contacts").c_str(), 0);
    fs::create_directories(home + "/.local/share/freebsdx/com.freebsdx.notes/notes");
    spill(home + "/.local/share/freebsdx/com.freebsdx.notes/notes/4.note", "garbage");
    restart();
    EXPECT_EQ(people(ContactsOpcode::Add, 0u, "+\nfirst=New\n").success_, 0u);
    EXPECT_EQ(notes(NotesOpcode::Add, 0u, "+\ntitle=x\n").id_, 5u);
    ::chmod((home + "/.local/share/freebsdx/com.freebsdx.contacts/contacts").c_str(), 0600);
    EXPECT_EQ(slurp(home + "/.local/share/freebsdx/com.freebsdx.contacts/contacts"), "+\nid=1\nfirst=Kept\n");
    EXPECT_EQ(slurp(home + "/.local/share/freebsdx/com.freebsdx.notes/notes/4.note"), "garbage");
}

TEST_F(OwnData, AFailedSaveIsSaidAndTheOldFileStays) {
    if (::getuid() == 0) GTEST_SKIP();
    restart();
    const uint32_t a = notes(NotesOpcode::Add, 0u, "+\ntitle=a\nbody=old\n").id_;
    fs::permissions(home + "/.local/share/freebsdx/com.freebsdx.notes/notes", fs::perms::owner_read | fs::perms::owner_exec);
    EXPECT_EQ(notes(NotesOpcode::Update, 0u, "+\nid=" + std::to_string(a) + "\nbody=new\n").success_, 0u);
    EXPECT_NE(slurp(home + "/.local/share/freebsdx/com.freebsdx.notes/notes/" + std::to_string(a) + ".note").find("body=old"), std::string::npos);
    fs::permissions(home + "/.local/share/freebsdx/com.freebsdx.notes/notes", fs::perms::owner_all);
    EXPECT_EQ(notes(NotesOpcode::Update, 0u, "+\nid=" + std::to_string(a) + "\nbody=new\n").success_, 1u);
    EXPECT_EQ(std::distance(fs::directory_iterator(home + "/.local/share/freebsdx/com.freebsdx.notes/notes"), {}), 1);    // nothing left lying about
}

TEST_F(OwnData, ManySavesOfOneFileEndWithTheLast) {
    int answered = 0;
    for (int i = 0; i < 200; ++i) safestore::write(home + "/x", std::to_string(i), [&](bool ok) { answered += ok; });
    safestore::remove(home + "/gone");
    ASSERT_TRUE(safestore::flush(5000));
    EXPECT_EQ(answered, 200);
    EXPECT_EQ(slurp(home + "/x"), "199");
}

// ── Contacts ────────────────────────────────────────────────────────────────

TEST_F(OwnData, ContactsFullerAndConverted) {
    spill(home + "/.freebsdx-contacts", "1|Mina|Kim|m@example.org|010-0000-1234|Example|short\n");
    restart();
    people(ContactsOpcode::ListAll);
    Contact c = contactFrom(readRecords(came).at(0));
    EXPECT_EQ(c.phones.at(0).second, "010-0000-1234");
    c.phones.emplace_back("Work", "02 555 0000");
    c.address = "Somewhere\nFar";
    setBirthday(c, "1990-12-24");
    EXPECT_EQ(people(ContactsOpcode::Update, 0u, writeAll<Contact>({c})).id_, 1u);
    restart();
    people(ContactsOpcode::ListAll);
    EXPECT_EQ(fieldsOf(contactFrom(readRecords(came).at(0))), fieldsOf(c));
    for (const char* words : {"mina kim", "kimmina", "025550", "0000-12", "example", "far"}) {
        ContactsSearchRequest q{};
        std::strncpy(q.query_, words, sizeof(q.query_) - 1);
        EXPECT_EQ(ask<ContactsListPage>("com.freebsdx.Contacts", ContactsOpcode::Search, q).total_, 1u) << words;
    }
    // Out to a file, in again: the same people, not twice.
    EXPECT_EQ(people(ContactsOpcode::ExportVCard, 0u).count_, 1u);
    const std::string card = came;
    EXPECT_EQ(people(ContactsOpcode::ImportVCard, 0u, card + card).count_, 2u);
    EXPECT_EQ(people(ContactsOpcode::Delete, 1u).count_, 1u);
    EXPECT_EQ(people(ContactsOpcode::ImportVCard, 0u, card).count_, 1u);
    EXPECT_EQ(people(ContactsOpcode::ListAll).count_, 1u);
    EXPECT_EQ(shown(dayOf(2026, 12, 20), dayOf(2026, 12, 31)), "12-24 Mina Kim's birthday");
}

// ── Calendar ────────────────────────────────────────────────────────────────

TEST_F(OwnData, OneDayOfASeriesOrAllOfThem) {
    restart();
    const uint32_t id = add(weekly("Class", kDec1));
    EXPECT_EQ(shown(kDec1, kDec31), "12-01 Class, 12-08 Class, 12-15 Class, 12-22 Class, 12-29 Class");
    // Only the 8th: the 9th instead.
    Event e = weekly("Moved", kDec1 + 8);
    const auto r = events(CalendarOpcode::UpdateEvent, CalendarChange{id, 1, kDec1 + 7, {}}, writeAll<Event>({e}));
    EXPECT_EQ(r.ok_, 1u);
    EXPECT_NE(r.id_, id);
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{id, 1, kDec1 + 14, {}}).ok_, 1u);
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{id, 1, kDec1 + 14, {}}).ok_, 0u);
    EXPECT_EQ(shown(kDec1, kDec31), "12-01 Class, 12-09 Moved, 12-22 Class, 12-29 Class");
    // All of them, seen on the 22nd and put on the 23rd. (The app sends back the days left out.)
    events(CalendarOpcode::EventsIn, CalendarDays{kDec1 + 21, kDec1 + 21, {}});
    e = eventFrom(readRecords(came).at(0));
    e.other.clear();
    e.title = "Lesson";
    e.day = kDec1 + 22;
    EXPECT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{id, 0, kDec1 + 21, {}}, writeAll<Event>({e})).id_, id);
    EXPECT_EQ(shown(kDec1, kDec31), "12-02 Lesson, 12-09 Moved, 12-23 Lesson, 12-30 Lesson");
    restart();
    EXPECT_EQ(shown(kDec1, kDec31), "12-02 Lesson, 12-09 Moved, 12-23 Lesson, 12-30 Lesson");
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{id, 0, kDec1 + 22, {}}).ok_, 1u);
    EXPECT_EQ(shown(kDec1, kDec31), "12-09 Moved");
}

TEST_F(OwnData, ASeriesWithNoDayLeftIsGone) {
    restart();
    Event e = weekly("Twice", kDec1);
    e.until = kDec1 + 7;
    const uint32_t id = add(e);
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{id, 1, kDec1, {}}).ok_, 1u);
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{id, 1, kDec1 + 7, {}}).ok_, 1u);
    EXPECT_EQ(events(CalendarOpcode::ExportIcs).id_, 0u);
}

TEST_F(OwnData, TheShortListHasEveryDayOfASeries) {
    restart();
    add(weekly("Class", kDec1));
    people(ContactsOpcode::Add, 0u, "+\nfirst=A\nbirthday=--12-03\n");
    CalendarListRequest q{};
    q.year_ = 2026;
    q.month_ = 12;
    q.page_ = 4;
    auto p = ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q);
    EXPECT_EQ(p.total_, 5u);
    EXPECT_EQ(p.day_, 29);
    server->setTrusted(true);                               // the shell also sees birthdays
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).total_, 6u);
}

TEST_F(OwnData, CalendarConvertedExportedAndImported) {
    const std::string old = "# FreeBSD-X Calendar — do not edit manually\n5|2026|12|24|18|30|20|0|15|0|Dinner \\| us|bring\\nwine|Home\n6|2026|2|30|0|0|0|0|0|0|No such day||\n";
    spill(home + "/.freebsdx-calendar", old);
    restart();
    EXPECT_EQ(shown(kDec1, kDec31), "12-24 Dinner | us");
    EXPECT_EQ(slurp(home + "/.freebsdx-calendar"), old);
    EXPECT_EQ(events(CalendarOpcode::ExportIcs).id_, 1u);
    const std::string file = came;
    EXPECT_EQ(ask<CalendarImportResult>("com.freebsdx.Calendar", CalendarOpcode::ImportIcs, 0u, file).imported_, 1u);
    EXPECT_EQ(shown(kDec1, kDec31), "12-24 Dinner | us");
    EXPECT_EQ(ask<CalendarImportResult>("com.freebsdx.Calendar", CalendarOpcode::ImportIcs, 0u, std::string("no")).imported_, 0u);
    // Short ones from the shell's quick add still work.
    CalendarEvent c{};
    c.year_ = 2026;
    c.month_ = 12;
    c.day_ = 25;
    std::strcpy(c.title_, "Quick");
    EXPECT_EQ(events(CalendarOpcode::AddEvent, c).ok_, 1u);
    c.day_ = 32;
    EXPECT_EQ(events(CalendarOpcode::AddEvent, c).ok_, 0u);
    restart();
    EXPECT_EQ(shown(kDec1, kDec31), "12-24 Dinner | us, 12-25 Quick");
}

TEST_F(OwnData, RemindersComeOnceEachTime) {
    ::setenv("TZ", "Asia/Seoul", 1);
    ::tzset();
    restart();
    Event e = weekly("Class", kDec1);
    e.start = 10 * 60;
    e.end = 11 * 60;
    e.reminder = 10;
    e.place = "Room 2";
    e.skipped = {kDec1 + 7};
    add(e);
    Event all_day = weekly("Holiday", kDec1 + 3);
    all_day.repeat = Repeat::Never;
    all_day.all_day = true;
    all_day.reminder = 1440;
    add(all_day);
    const auto at = [](int day, int h, int m, int s = 0) { return static_cast<std::time_t>(day) * 86400 + (h - 9) * 3600 + m * 60 + s; };
    const auto n = come(at(kDec1, 9, 49, 59), at(kDec1, 9, 50));
    ASSERT_EQ(n.size(), 1u);
    EXPECT_EQ(n[0].title, "In 10 minutes: Class");
    EXPECT_EQ(n[0].message, "10:00 · Room 2");
    EXPECT_TRUE(come(at(kDec1, 9, 50), at(kDec1, 9, 50, 1)).empty());
    {   // in the desktop's language
        auto& words = fbx::xkit::Translator::global();
        words.loadFromText("In {0} minutes={0}분 후\nTomorrow=내일\nAll day=종일\n");
        EXPECT_EQ(come(at(kDec1, 9, 49, 59), at(kDec1, 9, 50)).at(0).title, "10분 후: Class");
        const auto all_day = come(at(kDec1 + 1, 23, 59), at(kDec1 + 2, 0, 0)).at(0);
        EXPECT_EQ(all_day.title, "내일: Holiday");
        EXPECT_TRUE(all_day.message.starts_with("종일")) << all_day.message;
        words.loadFromText("");
    }
    EXPECT_TRUE(come(at(kDec1 + 7, 0, 0), at(kDec1 + 7, 23, 0)).empty());        // not that week
    EXPECT_EQ(come(at(kDec1 + 14, 9, 0), at(kDec1 + 14, 10, 30)).at(0).title, "Now: Class");   // asleep until then
    EXPECT_TRUE(come(at(kDec1 + 14, 9, 0), at(kDec1 + 14, 12, 0)).empty());      // and until it was over
    EXPECT_EQ(come(at(kDec1 + 1, 23, 59), at(kDec1 + 2, 0, 0)).at(0).title, "Tomorrow: Holiday");
    // In the list of reminders each week's is another.
    const auto r = CalendarService::reminders(at(kDec1 + 14, 8, 0));
    ASSERT_EQ(r.size(), 3u);
    EXPECT_NE(r[0].key, r[1].key);
    EXPECT_EQ(r[0].event_id, r[1].event_id);
    EXPECT_EQ(r[0].due, at(kDec1 + 14, 9, 50));
    ::unsetenv("TZ");
    ::tzset();
}

TEST_F(OwnData, AReminderAtTheTimeOfTheEvent) {
    ::setenv("TZ", "Asia/Seoul", 1);
    ::tzset();
    restart();
    CalendarEvent c{};
    c.year_ = 2026, c.month_ = 12, c.day_ = 1, c.hour_ = 17, c.end_hour_ = 17, c.end_minute_ = 30;
    c.flags_ = kCalendarRemindAtStart;
    std::strcpy(c.title_, "Call Mom");
    ASSERT_EQ(events(CalendarOpcode::AddEvent, c).ok_, 1u);
    const auto at = [](int day, int h, int m) { return static_cast<std::time_t>(day) * 86400 + (h - 9) * 3600 + m * 60; };
    EXPECT_TRUE(come(at(kDec1, 16, 50), at(kDec1, 16, 59)).empty());
    const auto n = come(at(kDec1, 16, 59), at(kDec1, 17, 0));
    ASSERT_EQ(n.size(), 1u);
    EXPECT_EQ(n[0].title, "Now: Call Mom");
    const auto r = CalendarService::reminders(at(kDec1, 12, 0));
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].due, r[0].start);
    // Listed as such, kept as such, and in a calendar file as an alarm at the start.
    CalendarListRequest q{};
    q.year_ = 2026, q.month_ = 12;
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).flags_, kCalendarRemindAtStart);
    restart();
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).flags_, kCalendarRemindAtStart);
    events(CalendarOpcode::ExportIcs);
    EXPECT_NE(came.find("TRIGGER:PT0M"), std::string::npos) << came;
    EXPECT_TRUE(formats::readIcs(came).events.at(0).remind_at_start);
    // Minutes before win over it: one reminder an event.
    c.reminder_min_ = 5;
    ASSERT_EQ(events(CalendarOpcode::AddEvent, c).ok_, 1u);
    q.page_ = 1;
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).flags_, 0u);
    ::unsetenv("TZ");
    ::tzset();
}

TEST_F(OwnData, TheAssistantDeletesOnlyWhatItAdded) {
    restart();
    const auto was = CalendarService::isAssistant;
    bool assistant = false;
    static bool* g_assistant;
    g_assistant = &assistant;
    CalendarService::isAssistant = [](const IpcSocket&) { return *g_assistant; };
    Event e = weekly("Dentist", kDec1);
    e.repeat = Repeat::Never;
    e.by_assistant = true;                                     // (said by the app: not believed)
    const uint32_t users = add(e);
    assistant = true;
    e.title = "Call Mom";
    const uint32_t its = add(e);
    CalendarListRequest q{};
    q.year_ = 2026, q.month_ = 12;
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).flags_, 0u);
    q.page_ = 1;
    EXPECT_EQ(ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q).flags_, kCalendarByAssistant);
    // Changed in Calendar, it's still the Assistant's.
    assistant = false;
    e.title = "Call Mom and Dad";
    ASSERT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{its, 0, 0, {}}, writeAll<Event>({e})).ok_, 1u);
    restart();
    assistant = true;
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{users, 0, 0, {}}).ok_, 0u);
    EXPECT_EQ(shown(kDec1, kDec1), "12-01 Dentist, 12-01 Call Mom and Dad");
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{its, 0, 0, {}}).ok_, 1u);
    EXPECT_EQ(shown(kDec1, kDec1), "12-01 Dentist");
    // The user's own go only by Calendar.
    assistant = false;
    EXPECT_EQ(events(CalendarOpcode::DeleteEvent, CalendarChange{users, 0, 0, {}}).ok_, 1u);
    CalendarService::isAssistant = was;
}

TEST_F(OwnData, TheAssistantMovesOnlyItsOwnReminders) {
    ::setenv("TZ", "Asia/Seoul", 1);
    ::tzset();
    restart();
    const auto was = CalendarService::isAssistant;
    static bool* g_assistant;
    bool assistant = false;
    g_assistant = &assistant;
    CalendarService::isAssistant = [](const IpcSocket&) { return *g_assistant; };
    Event users = weekly("Dentist", kDec1);
    users.repeat = Repeat::Never;
    const uint32_t dentist = add(users);
    Event series = weekly("Class", kDec1);
    const uint32_t classes = add(series);
    assistant = true;
    Event milk = weekly("Buy milk", kDec1);
    milk.repeat = Repeat::Never;
    milk.start = 9 * 60, milk.end = 9 * 60 + 15;
    milk.remind_at_start = true;
    const uint32_t its = add(milk);
    // Added in Calendar to the Assistant's reminder: notes and a place.
    assistant = false;
    milk.notes = "the oat one";
    milk.place = "Corner shop";
    ASSERT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{its, 0, kDec1, {}}, writeAll<Event>({milk})).ok_, 1u);
    assistant = true;

    // Not its own: the user's event, and anything it didn't add, stay.
    Event moved = users;
    moved.day = kDec1 + 2;
    EXPECT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{dentist, 0, kDec1, {}}, writeAll<Event>({moved})).ok_, 0u);
    moved = series;
    moved.day = kDec1 + 2;
    EXPECT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{classes, 0, kDec1, {}}, writeAll<Event>({moved})).ok_, 0u);
    EXPECT_EQ(shown(kDec1 + 2, kDec1 + 2), "");

    // Its own moves: the day and time it sends, and nothing else of what it sends.
    Event to;
    to.title = "Something else";
    to.notes = "";
    to.day = kDec1 + 1;
    to.start = 15 * 60, to.end = 15 * 60 + 15;
    ASSERT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{its, 0, kDec1, {}}, writeAll<Event>({to})).ok_, 1u);
    EXPECT_EQ(shown(kDec1, kDec1), "12-01 Dentist, 12-01 Class");
    EXPECT_EQ(shown(kDec1 + 1, kDec1 + 1), "12-02 Buy milk");
    events(CalendarOpcode::EventsIn, CalendarDays{kDec1 + 1, kDec1 + 1, {}});
    const Event now = eventFrom(readRecords(came).at(0));
    EXPECT_EQ(now.notes, "the oat one");
    EXPECT_EQ(now.place, "Corner shop");
    EXPECT_TRUE(now.by_assistant);
    EXPECT_TRUE(now.remind_at_start);
    const auto at = [](int day, int h, int m) { return static_cast<std::time_t>(day) * 86400 + (h - 9) * 3600 + m * 60; };
    EXPECT_TRUE(come(at(kDec1, 8, 59), at(kDec1, 9, 1)).empty());
    EXPECT_EQ(come(at(kDec1 + 1, 14, 59), at(kDec1 + 1, 15, 0)).size(), 1u);
    CalendarService::isAssistant = was;
}

// "At 3: call home", or from a calendar file with no end: it ends as it starts.
TEST_F(OwnData, AReminderAtTheStartOfWhatHasNoLength) {
    restart();
    Event call = weekly("Call home", kDec1);
    call.repeat = Repeat::Never;
    call.start = call.end = 15 * 60;
    call.reminder = 0;
    call.remind_at_start = true;
    ASSERT_NE(add(call), 0u);
    const auto at = [](int h, int m, int s) { return static_cast<std::time_t>(kDec1) * 86400 + (h - 9) * 3600 + m * 60 + s; };
    EXPECT_TRUE(come(at(14, 59, 20), at(14, 59, 50)).empty());
    EXPECT_EQ(come(at(14, 59, 50), at(15, 0, 20)).size(), 1u);
    EXPECT_TRUE(come(at(15, 0, 20), at(15, 0, 50)).empty());          // (once)
    EXPECT_EQ(come(at(14, 50, 0), at(15, 10, 0)).size(), 1u);         // asleep for a little
    EXPECT_TRUE(come(at(14, 50, 0), at(17, 0, 0)).empty());           // or till long after
}

TEST_F(OwnData, TheAssistantMovesItsOwnRepeatingReminders) {
    restart();
    const auto was = CalendarService::isAssistant;
    static bool* g_assistant;
    bool assistant = true;
    g_assistant = &assistant;
    CalendarService::isAssistant = [](const IpcSocket&) { return *g_assistant; };
    Event weekly_one = weekly("Stand-up", kDec1);              // Tuesdays: 12-01, 08, 15, 22, 29
    weekly_one.notes = "room 4";
    const uint32_t its = add(weekly_one);
    // The list says it repeats, and how.
    CalendarListRequest q{};
    q.year_ = 2026, q.month_ = 12;
    const auto first = ask<CalendarEventPage>("com.freebsdx.Calendar", CalendarOpcode::ListEvents, q);
    EXPECT_EQ(first.total_, 5u);
    EXPECT_EQ(first.flags_, kCalendarByAssistant | kCalendarRepeats);
    EXPECT_STREQ(first.repeat_, "Every week");
    EXPECT_EQ(first.event_id_, its);

    // One day of it, to 10:00 that day: a one-off then, the rest as they were.
    Event to;
    to.title = "Something else";
    to.day = kDec1 + 7;
    to.start = 10 * 60, to.end = 11 * 60;
    ASSERT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{its, 1, kDec1 + 7, {}}, writeAll<Event>({to})).ok_, 1u);
    EXPECT_EQ(shown(kDec1, kDec31), "12-01 Stand-up, 12-08 Stand-up, 12-15 Stand-up, 12-22 Stand-up, 12-29 Stand-up");
    events(CalendarOpcode::EventsIn, CalendarDays{kDec1 + 7, kDec1 + 7, {}});
    const Event one = eventFrom(readRecords(came).at(0));
    EXPECT_EQ(one.start, 10 * 60);
    EXPECT_EQ(one.repeat, Repeat::Never);
    EXPECT_EQ(one.notes, "room 4");
    EXPECT_TRUE(one.by_assistant);

    // The whole series, a day later: Wednesdays now, its rule and notes kept.
    to.day = kDec1 + 15;
    to.start = 9 * 60, to.end = 10 * 60;
    ASSERT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{its, 0, kDec1 + 14, {}}, writeAll<Event>({to})).ok_, 1u);
    EXPECT_EQ(shown(kDec1, kDec31), "12-02 Stand-up, 12-08 Stand-up, 12-16 Stand-up, 12-23 Stand-up, 12-30 Stand-up");
    events(CalendarOpcode::EventsIn, CalendarDays{kDec1 + 1, kDec1 + 1, {}});
    const Event series = eventFrom(readRecords(came).at(0));
    EXPECT_EQ(series.repeat, Repeat::Weekly);
    EXPECT_EQ(series.title, "Stand-up");
    EXPECT_EQ(series.notes, "room 4");
    EXPECT_TRUE(series.by_assistant);
    CalendarService::isAssistant = was;
}

TEST_F(OwnData, NonsenseIsRefused) {
    restart();
    for (const std::string& with : {std::string("x"), std::string("+\n"), std::string("+\nday=2026-13-01\n"), std::string(200 << 10, '+')}) {
        EXPECT_EQ(events(CalendarOpcode::AddEvent, 0u, with).ok_, 0u);
        EXPECT_EQ(events(CalendarOpcode::UpdateEvent, CalendarChange{1, 0, 0, {}}, with).ok_, 0u);
    }
    events(CalendarOpcode::EventsIn, CalendarDays{INT32_MIN, INT32_MAX, {}});
    events(CalendarOpcode::EventsIn, CalendarDays{INT32_MAX, INT32_MIN, {}});
    EXPECT_EQ(people(ContactsOpcode::Add).success_, 0u);
    EXPECT_EQ(notes(NotesOpcode::Add).success_, 0u);
    EXPECT_FALSE(fs::exists(home + "/.local/share/freebsdx/com.freebsdx.calendar/calendar"));
}
