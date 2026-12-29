#include "xserver/clock_rules.h"
#include <gtest/gtest.h>
#include <cstdlib>

using namespace fbx::xserver::clockrules;

namespace {

int64_t at(int y, int mo, int d, int h, int mi, int s = 0) {
    std::tm tm{};
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s; tm.tm_isdst = -1;
    return std::mktime(&tm);
}
struct Rules : ::testing::Test {
    Clock c;
    void zone(const char* z) { ::setenv("TZ", z, 1); ::tzset(); }
    void SetUp() override { zone("Asia/Seoul"); }
    uint32_t alarm(int minute, uint8_t days, int64_t now, const char* label = "") {
        Item i;
        i.on = true; i.minute = minute; i.days = days; i.label = label;
        return c.set(i, now);
    }
    uint32_t timer(int seconds, int64_t now) {
        Item i;
        i.timer = true; i.length = seconds;
        return c.set(i, now);
    }
    std::string ticks(int64_t now) {
        std::string s;
        for (const auto& h : c.tick(now)) s += (h.what == Happened::Rings ? "R" : h.what == Happened::Missed ? "M" : "G") + std::to_string(h.item.id);
        return s;
    }
};
constexpr uint8_t kWeekdays = 0x1f;

}  // namespace

TEST_F(Rules, OnceThenOff) {
    const auto now = at(2026, 12, 16, 22, 0);                // a Wednesday
    const auto id = alarm(7 * 60 + 30, 0, now);
    EXPECT_EQ(at(2026, 12, 17, 7, 30), c.items()[0].next);
    EXPECT_EQ("", ticks(at(2026, 12, 17, 7, 29, 59)));
    EXPECT_EQ("R1", ticks(at(2026, 12, 17, 7, 30)));
    EXPECT_EQ("", ticks(at(2026, 12, 17, 7, 30, 1)));
    ASSERT_TRUE(c.ringing());
    EXPECT_FALSE(c.items()[0].on);
    EXPECT_TRUE(c.stop(id));
    EXPECT_FALSE(c.ringing());
    EXPECT_EQ("", ticks(at(2026, 12, 18, 7, 30)));
    EXPECT_TRUE(c.start(id, at(2026, 12, 18, 7, 30)));
    EXPECT_EQ(at(2026, 12, 19, 7, 30), c.items()[0].next);
}

TEST_F(Rules, OnWeekdays) {
    EXPECT_EQ(at(2026, 12, 18, 7, 0), nextAlarm(7 * 60, kWeekdays, at(2026, 12, 17, 7, 0)));
    EXPECT_EQ(at(2026, 12, 21, 7, 0), nextAlarm(7 * 60, kWeekdays, at(2026, 12, 18, 7, 0)));
    EXPECT_EQ(at(2026, 12, 20, 7, 0), nextAlarm(7 * 60, 64, at(2026, 12, 16, 7, 0)));
    EXPECT_EQ(at(2026, 12, 23, 7, 0), nextAlarm(7 * 60, 4, at(2026, 12, 16, 7, 0))) << "a week on";
    EXPECT_EQ(at(2027, 1, 1, 0, 0), nextAlarm(0, 0, at(2026, 12, 31, 23, 59)));
    alarm(7 * 60, kWeekdays, at(2026, 12, 18, 6, 0));
    EXPECT_EQ("R1", ticks(at(2026, 12, 18, 7, 0)));
    EXPECT_TRUE(c.items()[0].on);
    EXPECT_EQ(at(2026, 12, 21, 7, 0), c.items()[0].next);
}

TEST_F(Rules, SummerTime) {
    zone("America/New_York");
    const auto spring = nextAlarm(2 * 60 + 30, 0, at(2026, 3, 7, 12, 0));      // 2:30 isn't there on the 8th
    EXPECT_NEAR(static_cast<double>(at(2026, 3, 8, 3, 0)), static_cast<double>(spring), 1800.0);
    EXPECT_EQ(at(2026, 3, 8, 7, 0), nextAlarm(7 * 60, 0x7f, at(2026, 3, 7, 7, 0)));
    EXPECT_EQ(23 * 3600, at(2026, 3, 8, 7, 0) - at(2026, 3, 7, 7, 0));
}

TEST_F(Rules, AnotherTimeZone) {
    zone("Asia/Seoul");
    const auto noon = at(2026, 12, 17, 12, 0);
    alarm(7 * 60, 0x7f, noon);
    EXPECT_EQ("", ticks(noon));
    EXPECT_FALSE(c.moved());
    zone("Europe/London");                                                       // (3 in the morning there)
    EXPECT_EQ("", ticks(noon + 1));
    EXPECT_TRUE(c.moved());
    EXPECT_EQ(at(2026, 12, 17, 7, 0), c.items()[0].next);
    EXPECT_EQ("", ticks(noon + 2));
    EXPECT_FALSE(c.moved());
    EXPECT_EQ("R1", ticks(at(2026, 12, 17, 7, 0)));
    // One that isn't there that day is looked for once, not each second.
    zone("America/New_York");
    alarm(2 * 60 + 30, 0, at(2027, 3, 13, 12, 0));
    (void)ticks(at(2027, 3, 13, 12, 0));
    (void)ticks(at(2027, 3, 13, 12, 1));
    EXPECT_FALSE(c.moved());
}

TEST_F(Rules, SnoozeAndAgain) {
    const auto t = at(2026, 12, 17, 7, 0);
    const auto id = alarm(7 * 60, 0x7f, t - 60);
    EXPECT_FALSE(c.snooze(id, t - 60)) << "it isn't ringing";
    EXPECT_EQ("R1", ticks(t));
    EXPECT_TRUE(c.snooze(id, t + 20));
    EXPECT_FALSE(c.ringing());
    EXPECT_EQ(t + 620, c.items()[0].due());
    EXPECT_EQ("", ticks(t + 619));
    EXPECT_EQ("R1", ticks(t + 620));
    EXPECT_EQ(at(2026, 12, 18, 7, 0), c.items()[0].next) << "tomorrow's is as it was";
    EXPECT_TRUE(c.snooze(id, t + 630));
    EXPECT_TRUE(c.stop(id)) << "no more snoozing";
    EXPECT_EQ("", ticks(t + 3600));
}

TEST_F(Rules, GivesUpAndMisses) {
    const auto t = at(2026, 12, 17, 7, 0);
    alarm(7 * 60, 0x7f, t - 60, "Up");
    EXPECT_EQ("R1", ticks(t));
    EXPECT_EQ("", ticks(t + kRingsFor - 1));
    EXPECT_EQ("G1", ticks(t + kRingsFor));
    EXPECT_FALSE(c.ringing());
    // Asleep from the evening until nine: not a word at nine, but a note.
    EXPECT_EQ("M1", ticks(at(2026, 12, 18, 9, 0)));
    EXPECT_FALSE(c.ringing());
    EXPECT_EQ(at(2026, 12, 19, 7, 0), c.items()[0].next);
    EXPECT_EQ("R1", ticks(at(2026, 12, 19, 7, 1, 30))) << "a little late is fine";
}

TEST_F(Rules, Timers) {
    const int64_t t = 1'800'000'000;
    const auto a = timer(300, t), b = timer(60, t);
    EXPECT_EQ("", ticks(t + 1000));
    EXPECT_TRUE(c.start(a, t));
    EXPECT_FALSE(c.start(a, t));
    EXPECT_TRUE(c.start(b, t));
    EXPECT_EQ("R2", ticks(t + 60));
    EXPECT_TRUE(c.pause(a, t + 100));
    EXPECT_EQ(200, c.items()[0].left);
    EXPECT_EQ("", ticks(t + 301));
    EXPECT_TRUE(c.start(a, t + 1000));
    EXPECT_EQ("R1G2", ticks(t + 1200));
    EXPECT_EQ(1u, c.ringingCount()) << "the other gave up";
    EXPECT_EQ(300, c.items()[0].left);
    EXPECT_TRUE(c.reset(a));
    EXPECT_FALSE(c.ringing());
}

TEST_F(Rules, TheClockSetBack) {
    const auto t = at(2026, 12, 17, 12, 0);
    alarm(7 * 60, 0, t);
    const auto id = timer(600, t);
    c.start(id, t);
    EXPECT_EQ("", ticks(t));
    EXPECT_EQ("", ticks(t - 10 * 3600));                    // 02:00
    EXPECT_EQ(at(2026, 12, 17, 7, 0), c.items()[0].next);
    EXPECT_EQ(t - 10 * 3600 + 600, c.items()[1].next);
}

TEST_F(Rules, KeptAndRead) {
    const auto t = at(2026, 12, 17, 6, 0);
    alarm(7 * 60, kWeekdays, t, "일어나 | now");
    const auto id = timer(90, t);
    c.start(id, t);
    c.pause(id, t + 30);
    EXPECT_EQ("", ticks(t + 40));
    Clock d;
    ASSERT_TRUE(d.read(c.text(), t + 60));
    ASSERT_EQ(2u, d.items().size());
    EXPECT_EQ("일어나 | now", d.items()[0].label);
    EXPECT_EQ(c.items()[0].next, d.items()[0].next);
    EXPECT_EQ(60, d.items()[1].left);
    // The desktop was begun again in the middle of ringing: it rings on.
    EXPECT_EQ("R1", ticks(at(2026, 12, 17, 7, 0)));
    ASSERT_TRUE(d.read(c.text(), t));
    EXPECT_EQ(1u, d.tick(at(2026, 12, 17, 7, 0, 10)).size());
    EXPECT_TRUE(d.ringing());

    EXPECT_FALSE(d.read("something else", t));
    ASSERT_TRUE(d.read("clock 1\nx\n1 0 1 999 5 0 0 0 0 bad\n2 1 0 0 0 0 0 0 0 no length\n3 0 1 0 60 0 0 0 0 fine\n3 0 1 0 60 0 0 0 0 twice\n", t));
    ASSERT_EQ(1u, d.items().size());
    EXPECT_EQ("fine", d.items()[0].label);
    EXPECT_GT(d.items()[0].next, t);
}

TEST_F(Rules, Limits) {
    const int64_t t = 1'800'000'000;
    for (size_t i = 0; i < kMost; ++i) EXPECT_NE(0u, timer(1, t));
    EXPECT_EQ(0u, timer(1, t));
    Item i;
    i.id = 777;
    EXPECT_EQ(0u, c.set(i, t));
    i.id = 1;
    EXPECT_EQ(0u, c.set(i, t)) << "a timer doesn't become an alarm";
    EXPECT_TRUE(c.remove(1));
    EXPECT_FALSE(c.remove(1));
}

TEST(ClockRing, Sounds) {
    const auto pcm = ring(80);
    EXPECT_LT(pcm.size(), 48000u);
    EXPECT_GT(*std::max_element(pcm.begin(), pcm.end()), 5000);
    EXPECT_EQ(0, pcm.back());
}
