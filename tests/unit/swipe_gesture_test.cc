// Three-finger swipes: which way, how many steps through the apps, the desktop shown.
#include "xserver/swipe_gesture.h"
#include <gtest/gtest.h>

using fbx::xserver::DesktopShown;
using fbx::xserver::SwipeGesture;
using Ends = SwipeGesture::Ends;

// A movement of (dx, dy) pointer pixels, in n small moves as a touchpad sends them;
// the steps it made through the apps.
static int move(SwipeGesture& g, float dx, float dy, int n = 20) {
    int steps = 0;
    for (int i = 0; i < n; ++i)
        steps += g.update(static_cast<int32_t>(dx * 100 / n), static_cast<int32_t>(dy * 100 / n));
    return steps;
}

TEST(Swipe, TwoFingersAreNotOurs) {
    SwipeGesture g;
    g.begin(2);
    EXPECT_FALSE(g.on());
    EXPECT_EQ(move(g, 0, 300), 0);
    EXPECT_EQ(g.end(false), Ends::Nothing);
}

TEST(Swipe, DownAndUp) {
    SwipeGesture g;
    g.begin(3);
    move(g, 10, 200);
    EXPECT_EQ(g.end(false), Ends::Down);
    g.begin(4);
    move(g, -15, -150);
    EXPECT_EQ(g.end(false), Ends::Up);
}

TEST(Swipe, TooShortOrSlantedOrCancelledIsNothing) {
    SwipeGesture g;
    g.begin(3);
    move(g, 0, 40);
    EXPECT_EQ(g.end(false), Ends::Nothing);
    g.begin(3);
    move(g, 0, 200);
    EXPECT_EQ(g.end(true), Ends::Nothing);
    g.begin(3);
    move(g, 120, 130);   // (as much sideways as down: neither)
    EXPECT_EQ(g.end(false), Ends::Nothing);
}

TEST(Swipe, SidewaysStepsThroughTheApps) {
    SwipeGesture g;
    g.begin(3);
    EXPECT_EQ(move(g, 60, 0), 0);                 // not far enough yet
    EXPECT_EQ(move(g, 40, 0), 1);                 // 100: the first
    EXPECT_EQ(move(g, 160, 0), 1);                // 260: the second
    EXPECT_EQ(move(g, -110, 0), -1);              // back to 150: back one
    EXPECT_EQ(g.end(false), Ends::Switched);
}

TEST(Swipe, BackWhereItStartedSwitchesNothing) {
    SwipeGesture g;
    g.begin(3);
    EXPECT_EQ(move(g, 260, 0), 2);
    EXPECT_EQ(move(g, -200, 0), -2);              // back to 60: as if never moved
    EXPECT_EQ(g.end(false), Ends::Nothing);
}

TEST(Swipe, LeftGoesBack) {
    SwipeGesture g;
    g.begin(3);
    EXPECT_EQ(move(g, -100, 0), -1);
    EXPECT_EQ(g.end(false), Ends::Switched);
}

TEST(Swipe, SidewaysStaysSidewaysWhenTheHandDrifts) {
    SwipeGesture g;
    g.begin(3);
    EXPECT_EQ(move(g, 120, 10), 1);
    move(g, 0, 300);                              // then down a lot
    EXPECT_EQ(g.end(false), Ends::Switched);      // still a switch, not the desktop
}

TEST(Swipe, CancelledWhileSwitchingSwitchesNothing) {
    SwipeGesture g;
    g.begin(3);
    move(g, 120, 0);
    EXPECT_TRUE(g.stepped());
    EXPECT_EQ(g.end(true), Ends::Nothing);
}

TEST(DesktopShown, PutsBackThoseStillAwayInFrontLast) {
    DesktopShown d;
    EXPECT_FALSE(d.on());
    d.hide({30, 20, 10});                         // 30 in front
    EXPECT_TRUE(d.on());
    const auto back = d.putBack([](uint32_t id) { return id != 20; });   // 20 opened meanwhile
    EXPECT_EQ(back, (std::vector<uint32_t>{10, 30}));
    EXPECT_FALSE(d.on());
}
