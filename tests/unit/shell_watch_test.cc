// When the shell is taken to have frozen, and when it isn't.
#include "xserver/shell_watch.h"
#include <gtest/gtest.h>

using fbx::xserver::ShellWatch;
using Do = ShellWatch::Do;
using namespace std::chrono_literals;

namespace {
const auto T0 = ShellWatch::Clock::time_point{} + 1h;

// A shell that started at T0 and answered at once.
ShellWatch answering() {
    ShellWatch w;
    w.begin(T0);
    EXPECT_EQ(Do::Ask, w.tick(T0 + 1s));
    w.answered(w.serial(), T0 + 1s);
    return w;
}
}  // namespace

TEST(ShellWatch, AsksEveryTwoSeconds) {
    ShellWatch w = answering();
    int asked = 0;
    for (auto t = T0 + 2s; t <= T0 + 9s; t += 1s)
        if (w.tick(t) == Do::Ask) { ++asked; w.answered(w.serial(), t); }
    EXPECT_EQ(4, asked);   // at 3, 5, 7 and 9 s
}

TEST(ShellWatch, AnsweringKeepsItGoing) {
    ShellWatch w = answering();
    for (auto t = T0 + 2s; t < T0 + 10min; t += 1s) {
        const Do d = w.tick(t);
        ASSERT_NE(Do::Stop, d);
        if (d == Do::Ask) w.answered(w.serial(), t + 500ms);
    }
}

TEST(ShellWatch, StoppedTenSecondsAfterItsLastAnswer) {
    ShellWatch w = answering();   // last answer at 1 s
    for (auto t = T0 + 2s; t < T0 + 11s; t += 1s) ASSERT_NE(Do::Stop, w.tick(t)) << (t - T0).count();
    EXPECT_EQ(Do::Stop, w.tick(T0 + 11s));
    // Once: then nothing, until another begins.
    EXPECT_FALSE(w.watching());
    EXPECT_EQ(Do::Nothing, w.tick(T0 + 12s));
}

TEST(ShellWatch, AStartGetsLonger) {
    ShellWatch w;
    w.begin(T0);
    for (auto t = T0 + 1s; t < T0 + 30s; t += 1s) ASSERT_NE(Do::Stop, w.tick(t)) << (t - T0).count();
    EXPECT_EQ(Do::Stop, w.tick(T0 + 30s));
}

TEST(ShellWatch, StoppedOrNotRunTimeDoesNotCount) {
    ShellWatch w = answering();
    // Stopped (a debugger) for a minute: not frozen.
    for (auto t = T0 + 2s; t < T0 + 62s; t += 1s) ASSERT_EQ(Do::Nothing, w.tick(t, true));
    // Then it has its ten seconds again.
    for (auto t = T0 + 62s; t < T0 + 71s; t += 1s) ASSERT_NE(Do::Stop, w.tick(t));
    EXPECT_EQ(Do::Stop, w.tick(T0 + 71s));   // (ten seconds after it could run again)
    // The machine slept (no tick for an hour): from when it woke.
    ShellWatch v = answering();
    EXPECT_EQ(Do::Nothing, v.tick(T0 + 1h));
    EXPECT_NE(Do::Stop, v.tick(T0 + 1h + 1s));
    for (auto t = T0 + 1h + 2s; t < T0 + 1h + 10s; t += 1s) ASSERT_NE(Do::Stop, v.tick(t));
    EXPECT_EQ(Do::Stop, v.tick(T0 + 1h + 10s));
}

TEST(ShellWatch, OnlyItsOwnAnswersCount) {
    ShellWatch w = answering();
    w.answered(w.serial() + 5, T0 + 9s);   // one never asked
    w.answered(0, T0 + 9s);
    for (auto t = T0 + 2s; t < T0 + 11s; t += 1s) (void)w.tick(t);
    EXPECT_EQ(Do::Stop, w.tick(T0 + 11s));
}

TEST(ShellWatch, AnEndedShellIsntWatched) {
    ShellWatch w = answering();
    w.end();
    for (auto t = T0 + 2s; t < T0 + 1min; t += 1s) ASSERT_EQ(Do::Nothing, w.tick(t));
}
