// When Super on its own opens the launcher (super_tap.h).
#include "xserver/super_tap.h"
#include <gtest/gtest.h>

using fbx::xserver::SuperTap;
using namespace std::chrono_literals;

namespace {
constexpr uint32_t kLeft = 125, kRight = 126, kSpace = 57, kA = 30;
const SuperTap::Clock::time_point t0{};
}  // namespace

TEST(SuperTap, PressedAndLetGoIsATapOnTheRelease) {
    SuperTap t;
    EXPECT_FALSE(t.key(kLeft, true, 0, t0));
    EXPECT_TRUE(t.key(kLeft, false, 0, t0 + 100ms));
    EXPECT_FALSE(t.key(kLeft, false, 0, t0 + 110ms));
    EXPECT_FALSE(t.key(kRight, true, 0, t0 + 1s));
    EXPECT_TRUE(t.key(kRight, false, 0, t0 + 1100ms));
}

TEST(SuperTap, NotWithAnotherKey) {
    SuperTap t;
    EXPECT_FALSE(t.key(kLeft, true, 0, t0));
    EXPECT_FALSE(t.key(kSpace, true, 0, t0 + 50ms));
    EXPECT_FALSE(t.key(kSpace, false, 0, t0 + 80ms));
    EXPECT_FALSE(t.key(kLeft, false, 0, t0 + 100ms));
    // Nor with the other Super, whichever is let go first.
    EXPECT_FALSE(t.key(kLeft, true, 0, t0 + 1s));
    EXPECT_FALSE(t.key(kRight, true, 0, t0 + 1010ms));
    EXPECT_FALSE(t.key(kLeft, false, 0, t0 + 1020ms));
    EXPECT_FALSE(t.key(kRight, false, 0, t0 + 1030ms));
}

TEST(SuperTap, NotWhileAnotherModifierIsDown) {
    SuperTap t;
    EXPECT_FALSE(t.key(kLeft, true, 1, t0));
    EXPECT_FALSE(t.key(kLeft, false, 1, t0 + 50ms));
}

// Typing fast, the last letter's release often comes after the next key's press.
TEST(SuperTap, AKeyLetGoMeanwhileDoesntMatter) {
    SuperTap t;
    EXPECT_FALSE(t.key(kA, true, 0, t0));
    EXPECT_FALSE(t.key(kLeft, true, 0, t0 + 50ms));
    EXPECT_FALSE(t.key(kA, false, 0, t0 + 60ms));
    EXPECT_TRUE(t.key(kLeft, false, 0, t0 + 120ms));
}

TEST(SuperTap, NotWhenHeldOrWithTheMouse) {
    SuperTap t;
    EXPECT_FALSE(t.key(kLeft, true, 0, t0));
    EXPECT_TRUE(t.key(kLeft, false, 0, t0 + SuperTap::kLongest));
    EXPECT_FALSE(t.key(kLeft, true, 0, t0 + 2s));
    EXPECT_FALSE(t.key(kLeft, false, 0, t0 + 2s + SuperTap::kLongest + 1ms));
    EXPECT_FALSE(t.key(kLeft, true, 0, t0 + 4s));
    t.cancel();
    EXPECT_FALSE(t.key(kLeft, false, 0, t0 + 4100ms));
}
