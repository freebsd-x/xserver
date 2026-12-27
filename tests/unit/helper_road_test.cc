// The road to the data helper: who hears an answer, and what happens when the helper ends.
// Here the test plays the helper; at the end the real one (XDATA) is asked for a note.
#include "xserver/calendar_due.h"
#include "xserver/helper_road.h"
#include "xserver/shared_text.h"
#include "xserver/told_text.h"

#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace fbx;
using namespace fbx::shared;
using namespace fbx::xserver;
using namespace std::chrono_literals;

namespace {

constexpr const char* kNotes = "com.freebsdx.Notes";

XBusMessage message(const char* service, uint32_t opcode, uint32_t txn, uint8_t first = 0) {
    XBusMessage m{};
    m.magic_ = XBUS_MAGIC;
    m.transaction_id_ = txn;
    m.opcode_ = opcode;
    std::strncpy(m.service_name_, service, sizeof(m.service_name_) - 1);
    m.payload_[0] = first;
    return m;
}
void send(IpcSocket& to, const XBusMessage& m, int fd = -1) {
    ASSERT_TRUE(to.sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd));
}
struct Came { XBusMessage msg; UniqueFd fd; };
std::optional<Came> next(IpcSocket& from, int ms = 2000) {
    pollfd p{from.fd(), POLLIN, 0};
    if (::poll(&p, 1, ms) <= 0) return std::nullopt;
    auto r = from.receiveMessage();
    if (!r || r->first.size() < sizeof(XBusMessage)) return std::nullopt;
    Came c;
    std::memcpy(&c.msg, r->first.data(), sizeof(c.msg));
    c.fd = std::move(r->second);
    return c;
}

struct Pair { UniqueFd a, b; };
Pair sockets() {
    int p[2];
    EXPECT_EQ(0, ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p));
    ::fcntl(p[0], F_SETFL, O_NONBLOCK);
    return {UniqueFd(p[0]), UniqueFd(p[1])};
}
struct App {
    std::shared_ptr<IpcSocket> server;    // the server's end
    std::unique_ptr<IpcSocket> own;
    App() {
        auto p = sockets();
        server = std::make_shared<IpcSocket>(std::move(p.a));
        own = std::make_unique<IpcSocket>(std::move(p.b));
    }
};

struct Road : ::testing::Test {
    void SetUp() override { ::signal(SIGPIPE, SIG_IGN); }     // (as the server does)
    std::unique_ptr<IpcSocket> helper;    // the last one started
    int  starts = 0, ended = 0, gave_up = 0;
    bool can_start = true;
    std::vector<XBusMessage>  told;
    std::vector<svc::Told>    notices;
    const IpcSocket*          assistant = nullptr;
    struct CameDue { int64_t since, until; std::string text; };
    std::vector<CameDue>      dues;
    HelperRoad::Clock::time_point time{};
    HelperRoad road{{kNotes}, {
        .start = [this]() -> UniqueFd {
            ++starts;
            if (!can_start) return {};
            auto p = sockets();
            helper = std::make_unique<IpcSocket>(std::move(p.b));
            return std::move(p.a);
        },
        .watch = [](int) {}, .unwatch = [](int) {},
        .broadcast = [this](const XBusMessage& m) { told.push_back(m); },
        .tell = [this](svc::Told t) { notices.push_back(std::move(t)); },
        .assistant = [this](std::string_view, const IpcSocket& c) { return &c == assistant; },
        .due = [this](HelperRoad::Span s, std::string text) { dues.push_back({s.since, s.until, std::move(text)}); },
        .ended = [this] { ++ended; },
        .gave_up = [this] { ++gave_up; },
        .now = [this] { return time; },
    }};
};

TEST_F(Road, EachHearsItsOwnAnswer) {
    App one, two;
    EXPECT_FALSE(road.running());
    road.ask(message(kNotes, 3, 7, 'a'), one.server);          // (the same number, from two)
    road.ask(message(kNotes, 4, 7, 'b'), two.server);
    EXPECT_EQ(starts, 1);
    auto a = next(*helper), b = next(*helper);
    ASSERT_TRUE(a && b);
    EXPECT_NE(a->msg.transaction_id_, b->msg.transaction_id_);
    EXPECT_NE(a->msg.transaction_id_, 0u);
    EXPECT_EQ(a->msg.payload_[0], 'a');
    send(*helper, message(kNotes, 4, b->msg.transaction_id_, 'B'));
    send(*helper, message(kNotes, 3, a->msg.transaction_id_, 'A'));
    road.readable();
    const auto to_one = next(*one.own), to_two = next(*two.own);
    ASSERT_TRUE(to_one && to_two);
    EXPECT_EQ(to_one->msg.transaction_id_, 7u);
    EXPECT_EQ(to_one->msg.payload_[0], 'A');
    EXPECT_EQ(to_two->msg.payload_[0], 'B');
    EXPECT_FALSE(next(*one.own, 0));
}

TEST_F(Road, DescriptorsGoBothWays) {
    App app;
    int p[2];
    ASSERT_EQ(0, ::pipe(p));
    UniqueFd out(p[0]), in(p[1]);
    road.ask(message(kNotes, 1, 5), app.server, std::move(in));
    auto q = next(*helper);
    ASSERT_TRUE(q && q->fd.isValid());
    send(*helper, message(kNotes, 1, q->msg.transaction_id_), q->fd.get());
    road.readable();
    auto r = next(*app.own);
    ASSERT_TRUE(r && r->fd.isValid());
    ASSERT_EQ(1, ::write(r->fd.get(), "x", 1));
    char c = 0;
    EXPECT_EQ(1, ::read(out.get(), &c, 1));
    EXPECT_EQ(c, 'x');
}

TEST_F(Road, OnlyWhatWasAskedIsPassedOn) {
    App app;
    road.ask(message(kNotes, 3, 7), app.server);
    const auto q = next(*helper);
    ASSERT_TRUE(q);
    send(*helper, message(kNotes, 3, q->msg.transaction_id_ + 1));                  // nobody asked
    send(*helper, message("com.freebsdx.Keychain", 3, q->msg.transaction_id_));     // another service's
    send(*helper, message("com.freebsdx.Lock", 1, 0));                             // told in another's name
    send(*helper, message(kNotes, 20, 0));
    road.readable();
    EXPECT_FALSE(next(*app.own, 0));
    ASSERT_EQ(told.size(), 1u);
    EXPECT_STREQ(told[0].service_name_, kNotes);
    send(*helper, message(kNotes, 3, q->msg.transaction_id_));
    send(*helper, message(kNotes, 3, q->msg.transaction_id_));                      // twice: once is enough
    road.readable();
    EXPECT_TRUE(next(*app.own));
    EXPECT_FALSE(next(*app.own, 0));
}

TEST_F(Road, NotOneOfItsServices) {
    App app;
    road.ask(message("com.freebsdx.Contacts", 3, 7, 'x'), app.server);
    road.ask(message(HelperRoad::kControl, 1, 8, 'x'), app.server);
    EXPECT_EQ(starts, 0);
    const auto a = next(*app.own), b = next(*app.own);
    ASSERT_TRUE(a && b);
    EXPECT_EQ(a->msg.payload_[0], 0);
}

TEST_F(Road, WhoWaitsIsAnsweredWhenItEnds) {
    App app;
    road.ask(message(kNotes, 3, 7, 'x'), app.server);
    ASSERT_TRUE(next(*helper));
    helper.reset();
    road.readable();
    EXPECT_FALSE(road.running());
    EXPECT_EQ(ended, 1);
    const auto a = next(*app.own);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->msg.transaction_id_, 7u);
    EXPECT_EQ(a->msg.opcode_, 3u);
    EXPECT_STREQ(a->msg.service_name_, kNotes);
    EXPECT_EQ(a->msg.payload_[0], 0);
    road.ask(message(kNotes, 3, 8, 'y'), app.server);          // the next one starts it again
    EXPECT_EQ(starts, 2);
    const auto q = next(*helper);
    ASSERT_TRUE(q);
    EXPECT_EQ(q->msg.payload_[0], 'y');                         // (and what ended it isn't asked again)
}

TEST_F(Road, NotStartedOverAndOver) {
    App app;
    for (int i = 0; i < 5; ++i) {
        road.ask(message(kNotes, 3, 7), app.server);
        helper.reset();
        road.readable();
        EXPECT_TRUE(next(*app.own)) << i;
    }
    EXPECT_EQ(starts, 3);
    EXPECT_EQ(gave_up, 1);
    time += 61s;
    road.ask(message(kNotes, 3, 7), app.server);
    EXPECT_EQ(starts, 4);
    EXPECT_TRUE(road.running());
}

TEST_F(Road, CantBeStarted) {
    App app;
    can_start = false;
    road.ask(message(kNotes, 3, 7), app.server);
    EXPECT_TRUE(next(*app.own));
    EXPECT_FALSE(road.running());
}

TEST_F(Road, AnAppThatsGone) {
    auto app = std::make_unique<App>();
    road.ask(message(kNotes, 3, 7), app->server);
    const auto q = next(*helper);
    ASSERT_TRUE(q);
    app.reset();
    send(*helper, message(kNotes, 3, q->msg.transaction_id_));
    road.readable();
    EXPECT_TRUE(road.running());
}

TEST_F(Road, ManyAtOnceComeInOrder) {
    App app;
    for (uint32_t i = 0; i < 200; ++i) road.ask(message(kNotes, 3, i + 1, static_cast<uint8_t>(i)), app.server);   // (more than the socket takes)
    for (uint32_t i = 0; i < 200; ++i) {
        auto q = next(*helper, 0);
        if (!q) { road.tick(); q = next(*helper); }
        ASSERT_TRUE(q) << i;
        ASSERT_EQ(q->msg.payload_[0], static_cast<uint8_t>(i));
    }
}

TEST_F(Road, FlushWaitsForTheHelper) {
    EXPECT_TRUE(road.flush(100));                               // none runs: nothing to wait for
    App app;
    road.ask(message(kNotes, 3, 7), app.server);
    ASSERT_TRUE(next(*helper));
    EXPECT_FALSE(road.flush(50));                               // no answer
    ASSERT_TRUE(next(*helper));
    std::thread t([this] {
        const auto q = next(*helper);
        ASSERT_TRUE(q);
        EXPECT_STREQ(q->msg.service_name_, HelperRoad::kControl);
        send(*helper, q->msg);
    });
    EXPECT_TRUE(road.flush(3000));
    t.join();
    helper.reset();
    EXPECT_FALSE(road.flush(3000));                             // it ended meanwhile
}

TEST_F(Road, ItsToldToRereadOnlyWhileItRuns) {
    road.reread("com.freebsdx.notes");
    EXPECT_EQ(starts, 0);
    App app;
    road.ask(message(kNotes, 3, 7), app.server);
    ASSERT_TRUE(next(*helper));
    road.reread("com.freebsdx.notes");
    const auto q = next(*helper);
    ASSERT_TRUE(q);
    EXPECT_STREQ(q->msg.service_name_, HelperRoad::kControl);
    EXPECT_EQ(q->msg.opcode_, static_cast<uint32_t>(HelperRoad::Control::Reread));
    EXPECT_STREQ(reinterpret_cast<const char*>(q->msg.payload_), "com.freebsdx.notes");
}

TEST_F(Road, SaysWhoAsks) {
    App desktop, app, helpful;
    desktop.server->setTrusted(true);
    assistant = helpful.server.get();
    for (App* a : {&desktop, &app, &helpful}) road.ask(message(kNotes, 1, 9), a->server);
    const uint32_t both = HelperRoad::FromDesktop | HelperRoad::FromAssistant;
    const uint32_t who[] = {HelperRoad::FromDesktop, 0, HelperRoad::FromAssistant};
    App* const apps[] = {&desktop, &app, &helpful};
    for (int i = 0; i < 3; ++i) {
        const auto q = next(*helper);
        ASSERT_TRUE(q);
        EXPECT_EQ(q->msg.transaction_id_ & both, who[i]);
        send(*helper, message(kNotes, 1, q->msg.transaction_id_));
        road.readable();
        const auto r = next(*apps[i]->own);
        ASSERT_TRUE(r);
        EXPECT_EQ(r->msg.transaction_id_, 9u);
    }
}

TEST_F(Road, WhatsDueIsAskedAgainIfItEnds) {
    road.askDue({100, 160});                                  // (starts it)
    EXPECT_EQ(starts, 1);
    road.askDue({100, 220});                                  // one at a time
    auto q = next(*helper);
    ASSERT_TRUE(q);
    HelperRoad::Span s{};
    std::memcpy(&s, q->msg.payload_, sizeof(s));
    EXPECT_EQ(s.until, 160);
    EXPECT_FALSE(next(*helper, 0));
    helper.reset();                                           // it ends without a word
    road.readable();
    EXPECT_EQ(ended, 1);
    EXPECT_TRUE(dues.empty());
    road.askDue({100, 220});
    EXPECT_EQ(starts, 2);
    q = next(*helper);
    ASSERT_TRUE(q);
    const UniqueFd with = toShared("what came");
    send(*helper, q->msg, with.get());
    send(*helper, q->msg, with.get());                        // (once is enough)
    road.readable();
    ASSERT_EQ(dues.size(), 1u);
    EXPECT_EQ(dues[0].since, 100);
    EXPECT_EQ(dues[0].until, 220);
    EXPECT_EQ(dues[0].text, "what came");
    // One that never answers is ended.
    road.askDue({220, 280});
    for (int i = 0; i < 29; ++i) road.tick();
    EXPECT_EQ(ended, 1);
    road.tick();
    EXPECT_EQ(ended, 2);
    EXPECT_FALSE(road.running());
}

TEST_F(Road, ItsNoticesComeAsTheyWere) {
    App app;
    road.ask(message(kNotes, 3, 7), app.server);
    ASSERT_TRUE(next(*helper));
    const auto tell = [&](const std::string& text) {
        const UniqueFd fd = toShared(text);
        send(*helper, message(HelperRoad::kControl, static_cast<uint32_t>(HelperRoad::Control::Tell), 0), fd.get());
        road.readable();
    };
    svc::Told t{"System", "The key wasn't removed", {"{0} couldn't be changed.", "/home/a b/한글"}};
    t.kept = true;
    tell(packTold(t));
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].app, "System");
    EXPECT_EQ(notices[0].title.text, "The key wasn't removed");
    EXPECT_FALSE(notices[0].title.fills);
    EXPECT_EQ(notices[0].why.text, "{0} couldn't be changed.");
    EXPECT_EQ(notices[0].why.a, "/home/a b/한글");
    EXPECT_TRUE(notices[0].why.fills && notices[0].kept);
    for (const std::string& bad : {std::string{}, std::string("x"), std::string("a\0b\0", 4), packTold(t) + "more", std::string(10, '\0'), std::string(20000, 'x')}) tell(bad);
    EXPECT_EQ(notices.size(), 1u);
    send(*helper, message(HelperRoad::kControl, static_cast<uint32_t>(HelperRoad::Control::Tell), 0));     // (nothing with it)
    road.readable();
    EXPECT_EQ(notices.size(), 1u);
}

// The real one, in a home folder of its own: it answers, says when it's saved, and ends with us.
TEST(XData, AnswersAndEndsWithTheServer) {
    const char* xdata = std::getenv("XDATA");
    if (!xdata) GTEST_SKIP() << "XDATA not set";
    char home[] = "/tmp/xdata-test-XXXXXX";
    ASSERT_NE(::mkdtemp(home), nullptr);
    pid_t pid = -1;
    {
        std::vector<svc::Told> notices;
        std::optional<std::string> came_due;
        HelperRoad road({kNotes, "com.freebsdx.WebData", "com.freebsdx.WakeOnLan", "com.freebsdx.CrashReporter",
                         "com.freebsdx.EnvVars", "com.freebsdx.SshKeys", "com.freebsdx.TextReplacement",
                         "com.freebsdx.Contacts", "com.freebsdx.Calendar", "com.freebsdx.Reminder"}, {
            .start = [&]() -> UniqueFd {
                auto p = sockets();
                pid = ::fork();
                if (pid == 0) {
                    ::setenv("HOME", home, 1);
                    ::dup2(p.b.get(), 3);                       // (without close-on-exec)
                    if (p.b.get() == 3) ::fcntl(3, F_SETFD, 0);
                    ::execl(xdata, "xdata", nullptr);
                    ::_exit(127);
                }
                return std::move(p.a);
            },
            .watch = [](int) {}, .unwatch = [](int) {}, .broadcast = {}, .tell = [&](svc::Told t) { notices.push_back(std::move(t)); }, .assistant = {}, .due = [&](HelperRoad::Span, std::string text) { came_due = std::move(text); }, .ended = {}, .gave_up = {},
        });
        App app;
        road.ask(message(kNotes, static_cast<uint32_t>(NotesOpcode::ListAll), 7), app.server);
        std::optional<Came> a;
        for (int i = 0; i < 100 && !a; ++i) { road.tick(); a = next(*app.own, 50); }
        ASSERT_TRUE(a);
        NotesStatusResponse r{};
        std::memcpy(&r, a->msg.payload_, sizeof(r));
        EXPECT_EQ(r.success_, 1u);
        EXPECT_TRUE(road.flush(5000));

        const char* service[] = {"com.freebsdx.WebData", "com.freebsdx.WakeOnLan", "com.freebsdx.CrashReporter",
                                 "com.freebsdx.EnvVars", "com.freebsdx.SshKeys", "com.freebsdx.TextReplacement"};
        const uint32_t op[] = {static_cast<uint32_t>(WebDataOpcode::Bookmarks), static_cast<uint32_t>(WakeOnLanOpcode::AddTarget), static_cast<uint32_t>(CrashOpcode::ListReports),
                               static_cast<uint32_t>(EnvVarOpcode::ListVars), static_cast<uint32_t>(SshKeyOpcode::ListKeys), static_cast<uint32_t>(TextReplacementOpcode::ListShortcuts)};
        for (int i = 0; i < 6; ++i) {                          // (one with no name can't be added: it says so)
            road.ask(message(service[i], op[i], 20 + i), app.server);
            std::optional<Came> b;
            for (int n = 0; n < 100 && !b; ++n) { road.tick(); b = next(*app.own, 50); }
            ASSERT_TRUE(b) << service[i];
            EXPECT_STREQ(b->msg.service_name_, service[i]);
            EXPECT_EQ(b->msg.transaction_id_, 20u + i);
        }
        // An event with a reminder: it's told of once its time has come, and is in the list.
        const std::time_t now = std::time(nullptr), start = (now / 60 + 2) * 60;
        std::tm at{};
        ::localtime_r(&start, &at);
        CalendarEvent e{};
        e.year_ = static_cast<uint16_t>(at.tm_year + 1900), e.month_ = static_cast<uint8_t>(at.tm_mon + 1), e.day_ = static_cast<uint8_t>(at.tm_mday);
        e.hour_ = e.end_hour_ = static_cast<uint8_t>(at.tm_hour), e.minute_ = e.end_minute_ = static_cast<uint8_t>(at.tm_min);
        e.flags_ = kCalendarRemindAtStart;
        std::strcpy(e.title_, "Tea");
        XBusMessage add = message("com.freebsdx.Calendar", static_cast<uint32_t>(CalendarOpcode::AddEvent), 30);
        std::memcpy(add.payload_, &e, sizeof(e));
        const auto answered = [&](const XBusMessage& q) {
            road.ask(q, app.server);
            std::optional<Came> b;
            for (int n = 0; n < 100 && !b; ++n) { road.tick(); b = next(*app.own, 50); }
            return b;
        };
        ASSERT_TRUE(answered(add));
        auto reminders = answered(message("com.freebsdx.Reminder", static_cast<uint32_t>(ReminderOpcode::ListReminders), 31));
        ASSERT_TRUE(reminders);
        ReminderPage page{};
        std::memcpy(&page, reminders->msg.payload_, sizeof(page));
        EXPECT_STREQ(page.title_, "Tea");
        ASSERT_TRUE(answered(message("com.freebsdx.Contacts", static_cast<uint32_t>(ContactsOpcode::List), 32)));
        const auto due_in = [&](std::time_t since, std::time_t until) {
            came_due.reset();
            road.askDue({since, until});
            for (int n = 0; n < 100 && !came_due; ++n) { std::this_thread::sleep_for(20ms); road.readable(); }
            return due::read(came_due.value_or("?"));
        };
        EXPECT_TRUE(due_in(start - 60, start - 1).empty());
        ASSERT_TRUE(came_due);
        const auto tea = due_in(start - 1, start);
        ASSERT_EQ(tea.size(), 1u);
        EXPECT_EQ(due::said(tea[0]).title, "Now: Tea");
        for (int n = 0; n < 100 && notices.empty(); ++n) { road.tick(); std::this_thread::sleep_for(20ms); }
        ASSERT_EQ(notices.size(), 1u);
        EXPECT_EQ(notices[0].title.text, "The computer wasn't added");
    }
    int st = -1;
    for (int i = 0; i < 100 && ::waitpid(pid, &st, WNOHANG) == 0; ++i) std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0) << st;
    ASSERT_EQ(std::string(home).rfind("/tmp/xdata-test-", 0), 0u);
    std::filesystem::remove_all(home);
}

}  // namespace
