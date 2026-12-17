// When the shell is started again after it ended, and when it's left.
#include "xserver/shell_keeper.h"
#include <gtest/gtest.h>

using fbx::xserver::ShellKeeper;
using namespace std::chrono_literals;

TEST(ShellKeeper, AtOnceThenLaterThenNot) {
    ShellKeeper k;
    const auto t = ShellKeeper::Clock::time_point{} + 1h;
    EXPECT_EQ(0s, k.ended(t));
    EXPECT_EQ(2s, k.ended(t + 5s));
    EXPECT_EQ(4s, k.ended(t + 10s));
    EXPECT_FALSE(k.ended(t + 15s));
}

TEST(ShellKeeper, OneNowAndThenIsAlwaysStartedAgain) {
    ShellKeeper k;
    auto t = ShellKeeper::Clock::time_point{} + 1h;
    for (int i = 0; i < 50; ++i, t += 61s) EXPECT_EQ(0s, k.ended(t)) << i;
}

TEST(ShellKeeper, ANewSessionBeginsAfresh) {
    ShellKeeper k;
    const auto t = ShellKeeper::Clock::time_point{} + 1h;
    for (int i = 0; i < 4; ++i) (void)k.ended(t);
    k.begin();
    EXPECT_EQ(0s, k.ended(t + 1s));
}
