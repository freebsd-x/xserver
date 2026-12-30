#include "xserver/at_work.h"
#include "xserver/idle_policy.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::idle;

namespace {
Decision at(uint32_t idle, Settings s = {600, 600, 30}) {
    Now n;
    n.idle_secs = idle;
    return decide(s, n);
}
Decision locked(uint32_t idle, uint32_t since_lock, Settings s = {600, 600, 30}) {
    Now n;
    n.idle_secs = idle;
    n.locked = true;
    n.locked_secs = since_lock;
    return decide(s, n);
}
}  // namespace

TEST(Idle, DimsThenLocksThenGoesDark) {
    EXPECT_EQ(at(584).phase, Phase::Active);
    EXPECT_EQ(at(585).phase, Phase::Dim);
    EXPECT_FALSE(at(599).lock);
    EXPECT_TRUE(at(600).lock);
    EXPECT_EQ(at(600).phase, Phase::Dim);             // dimmed still: nobody's there to light up for
    EXPECT_EQ(locked(601, 0).phase, Phase::Dim);      // (the second it locks, and the one after)
    EXPECT_EQ(locked(629, 29).phase, Phase::Dim);
    EXPECT_EQ(locked(630, 30).phase, Phase::Off);
    EXPECT_EQ(locked(3, 20).phase, Phase::Active);    // a key: the password is typed on a bright screen
}

TEST(Idle, LockingByItselfDoesntLightTheScreenUp) {
    const Settings never_dark{600, 0, 30};
    EXPECT_EQ(at(600, never_dark).phase, Phase::Dim);
    EXPECT_EQ(locked(900, 300, never_dark).phase, Phase::Dim);      // dimmed till somebody comes
    EXPECT_EQ(locked(1, 300, never_dark).phase, Phase::Active);
    const Settings quick{20, 0, 30};                                // too soon to have been dimmed
    EXPECT_EQ(at(20, quick).phase, Phase::Active);
    EXPECT_EQ(locked(25, 5, quick).phase, Phase::Active);
    EXPECT_EQ(locked(700, 700).phase, Phase::Off);                  // by hand, long ago
    EXPECT_EQ(locked(700, 700, never_dark).phase, Phase::Active);   // by hand: as it was
}

TEST(Idle, DarkBeforeLockingWhenThatsSooner) {
    const Settings s{600, 120, 30};
    EXPECT_EQ(at(105, s).phase, Phase::Dim);
    EXPECT_EQ(at(120, s).phase, Phase::Off);
    EXPECT_FALSE(at(599, s).lock);
    EXPECT_TRUE(at(600, s).lock);                     // and locks all the same
    EXPECT_EQ(at(600, s).phase, Phase::Off);
    EXPECT_EQ(locked(601, 1, s).phase, Phase::Off);   // without lighting up for it
}

TEST(Idle, NeverMeansNever) {
    EXPECT_FALSE(at(1000000, {0, 600, 30}).lock);
    EXPECT_EQ(at(1000000, {0, 600, 30}).phase, Phase::Off);
    EXPECT_TRUE(at(1000000, {600, 0, 30}).lock);
    EXPECT_EQ(locked(1000000, 1000000, {600, 0, 30}).phase, Phase::Active);
    EXPECT_EQ(at(1000000, {0, 0, 30}).phase, Phase::Active);
    EXPECT_EQ(at(10, {30, 600, 30}).phase, Phase::Active);   // too short to warn of
}

TEST(Idle, AHoldStopsItUntilLocked) {
    Now n;
    n.idle_secs = 10000;
    n.held = true;
    EXPECT_FALSE(decide({600, 600, 30}, n).lock);
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Active);
    n.locked = true;
    n.locked_secs = 40;
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Off);
}

TEST(Idle, TheGreeterIsNeverLocked) {
    Now n;
    n.idle_secs = 10000;
    n.at_greeter = true;
    EXPECT_FALSE(decide({600, 600, 30}, n).lock);
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Off);
}

TEST(Idle, LockedByHandGoesDarkAfterAWhileAndInputBringsItBack) {
    EXPECT_EQ(locked(2, 2).phase, Phase::Active);
    EXPECT_EQ(locked(30, 30).phase, Phase::Off);
    EXPECT_EQ(locked(0, 300).phase, Phase::Active);
}

TEST(Idle, LidClosedIsDarkAtOnceAndLocks) {
    Now n;
    n.lid_closed = true;
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Off);
    EXPECT_TRUE(decide({600, 600, 30}, n).lock);
    n.held = true;                                    // a video does not keep it on
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Off);
    EXPECT_EQ(decide({0, 0, 30}, n).phase, Phase::Off);   // nor "never"
    EXPECT_FALSE(decide({0, 0, 30}, n).lock);         // auto-lock off: not locked
    n.at_greeter = true;
    EXPECT_FALSE(decide({600, 600, 30}, n).lock);     // nobody to lock out
    n.at_greeter = false;
    n.locked = true;
    EXPECT_FALSE(decide({600, 600, 30}, n).lock);     // already
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Off);
    n.lid_closed = false;                             // opened: the lock screen is seen
    n.locked_secs = 1000;
    EXPECT_EQ(decide({600, 600, 30}, n).phase, Phase::Active);
}

TEST(Idle, NoSleepInTheMiddleOfASong) {
    Settings s{600, 600, 30};
    s.sleep_secs = 900;
    Now n;
    n.idle_secs = 5000;
    n.work_secs = 0;                                  // it plays
    EXPECT_FALSE(decide(s, n).sleep);
    EXPECT_TRUE(decide(s, n).lock);                   // the screen locks and goes dark all the same
    n.locked = true;
    n.locked_secs = 4400;
    EXPECT_EQ(decide(s, n).phase, Phase::Off);
    EXPECT_FALSE(decide(s, n).sleep);
    n.work_secs = 899;                                // its end: from there on
    EXPECT_FALSE(decide(s, n).sleep);
    n.work_secs = 900;
    EXPECT_TRUE(decide(s, n).sleep);
    n.idle_secs = 10;                                 // a key since
    EXPECT_FALSE(decide(s, n).sleep);
}

TEST(Idle, SleepsOnceWhenAsked) {
    Settings s{600, 600, 30};
    s.sleep_secs = 900;
    Now n;
    n.idle_secs = 899;
    EXPECT_FALSE(decide(s, n).sleep);
    n.idle_secs = 900;
    EXPECT_TRUE(decide(s, n).sleep);
    n.locked = true;
    EXPECT_TRUE(decide(s, n).sleep);                  // locked or not
    n.slept = true;
    EXPECT_FALSE(decide(s, n).sleep);                 // woken without a key: stays awake
    n.slept = false;
    n.held = true;
    EXPECT_FALSE(decide(s, n).sleep);                 // a film
    n.held = false;
    n.at_greeter = true;
    EXPECT_FALSE(decide(s, n).sleep);
    s.sleep_secs = 0;
    n.at_greeter = false;
    n.idle_secs = 1u << 30;
    EXPECT_FALSE(decide(s, n).sleep);                 // never
}

// A dark screen: a mouse that trembles a unit now and then doesn't wake it; one that's moved does.
TEST(IdleTremor, AMouseThatOnlyTremblesDoesntWakeIt) {
    using namespace std::chrono_literals;
    Tremor t;
    auto now = Tremor::Clock::now();
    for (int i = 0; i < 100; ++i) {           // a unit every two minutes, all night
        EXPECT_TRUE(t.ignore(1, 0, now));
        now += 120s;
    }
    EXPECT_TRUE(t.ignore(0, 0, now));          // (and none at all)
}

TEST(IdleTremor, AMouseThatsMovedWakesIt) {
    using namespace std::chrono_literals;
    Tremor t;
    auto now = Tremor::Clock::now();
    EXPECT_FALSE(t.ignore(12, -3, now));       // a real move: at once
    // A slow one: small steps close together add up.
    EXPECT_TRUE(t.ignore(1, 1, now += 10ms));
    EXPECT_TRUE(t.ignore(1, 1, now += 10ms));
    EXPECT_FALSE(t.ignore(1, 0, now += 10ms));
    // Spread out, they don't.
    EXPECT_TRUE(t.ignore(2, 0, now += 2s));
    EXPECT_TRUE(t.ignore(2, 0, now += 2s));
    EXPECT_TRUE(t.ignore(2, 0, now += 2s));
}

TEST(AtWork, UntilTheLastOfThemHasEnded) {
    using fbx::xserver::AtWork;
    EXPECT_FALSE(AtWork::any());
    {
        const AtWork backup;
        { const AtWork install; EXPECT_TRUE(AtWork::any()); }
        EXPECT_TRUE(AtWork::any());
    }
    EXPECT_FALSE(AtWork::any());
}
