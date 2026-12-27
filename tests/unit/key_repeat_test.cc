// KeyRepeat: a held key types again and again (libinput only reports press and
// release). Times are milliseconds from an arbitrary start.
#include "xserver/key_repeat.h"
#include <gtest/gtest.h>

namespace fbx::xserver {
namespace {
using shared::InputEventType;
using ms = std::chrono::milliseconds;
const KeyRepeat::Clock::time_point t0{};

shared::InputMessage key(int32_t code, int32_t state, uint32_t mods = 0, int32_t ch = 0) {
    shared::InputMessage m{};
    m.type_ = InputEventType::KeyPress;
    m.value_a_ = code;
    m.value_b_ = state;
    m.modifiers_ = mods;
    m.char_value_ = ch;
    return m;
}
auto at(int t) { return t0 + ms(t); }

// How many repeats ticks every 16 ms from `from` to `to` would get.
int repeatsBetween(KeyRepeat& r, int from, int to) {
    int n = 0;
    for (int t = from; t <= to; t += 16)
        if (r.due(at(t))) ++n;
    return n;
}
}  // namespace

TEST(KeyRepeatTest, AHeldKeyRepeatsAfterTheDelayAsTheSameKey) {
    KeyRepeat r;
    r.note(key(30, 1, 1, 'A'), at(0));             // Shift+A
    EXPECT_FALSE(r.due(at(499)));
    auto again = r.due(at(500));
    ASSERT_TRUE(again);
    EXPECT_EQ(again->type_, InputEventType::KeyPress);
    EXPECT_EQ(again->value_a_, 30);
    EXPECT_EQ(again->value_b_, KeyRepeat::kRepeatState);
    EXPECT_EQ(again->modifiers_, 1u);
    EXPECT_EQ(again->char_value_, 'A');
}

TEST(KeyRepeatTest, ItRepeatsAboutThirtyTimesASecond) {
    KeyRepeat r;
    r.note(key(14, 1), at(0));                     // Backspace
    const int n = repeatsBetween(r, 0, 1500);      // a second of repeating
    EXPECT_GE(n, 29);
    EXPECT_LE(n, 32);
}

TEST(KeyRepeatTest, LettingGoStopsIt) {
    KeyRepeat r;
    r.note(key(14, 1), at(0));
    EXPECT_TRUE(r.due(at(600)));
    r.note(key(14, 0), at(610));
    EXPECT_EQ(repeatsBetween(r, 620, 2000), 0);
}

TEST(KeyRepeatTest, AnotherKeyTakesOverAndStartsItsOwnDelay) {
    KeyRepeat r;
    r.note(key(30, 1), at(0));                     // a
    EXPECT_TRUE(r.due(at(500)));
    r.note(key(48, 1), at(520));                   // b, a still held
    EXPECT_FALSE(r.due(at(600)));                  // b's own delay
    auto again = r.due(at(1020));
    ASSERT_TRUE(again);
    EXPECT_EQ(again->value_a_, 48);
    r.note(key(30, 0), at(1030));                  // letting go of a: b goes on
    EXPECT_TRUE(r.due(at(1100)));
}

TEST(KeyRepeatTest, ModifiersLocksEscAndPrintScreenDontRepeat) {
    for (int code : {29, 97, 42, 54, 56, 100, 125, 126, 58, 69, 70, 1, 99}) {
        KeyRepeat r;
        r.note(key(code, 1), at(0));
        EXPECT_EQ(repeatsBetween(r, 0, 2000), 0) << "keycode " << code;
    }
}

TEST(KeyRepeatTest, NothingWithAltOrSuperHeldRepeats) {
    KeyRepeat r;
    r.note(key(16, 1, 8), at(0));                  // Super+Q: one window, not all
    EXPECT_EQ(repeatsBetween(r, 0, 2000), 0);
    r.note(key(15, 1, 4), at(0));                  // Alt+Tab
    EXPECT_EQ(repeatsBetween(r, 0, 2000), 0);
    r.note(key(105, 1, 2), at(0));                 // Ctrl+Left (a word back) does
    EXPECT_GT(repeatsBetween(r, 0, 2000), 0);
}

TEST(KeyRepeatTest, AModifierPressedMidRepeatStopsIt) {
    KeyRepeat r;
    r.note(key(30, 1), at(0));
    EXPECT_TRUE(r.due(at(500)));
    r.note(key(42, 1), at(510));                   // Shift down
    EXPECT_EQ(repeatsBetween(r, 520, 2000), 0);
}

TEST(KeyRepeatTest, ALateTickGetsOneRepeatNotABurst) {
    KeyRepeat r;
    r.note(key(14, 1), at(0));
    EXPECT_TRUE(r.due(at(2000)));                  // a busy loop: 1.5 s late
    EXPECT_FALSE(r.due(at(2001)));
    EXPECT_TRUE(r.due(at(2040)));
}

TEST(KeyRepeatTest, ItsOwnRepeatsAndStopAreIgnoredOrEndIt) {
    KeyRepeat r;
    r.note(key(30, 1), at(0));
    auto again = r.due(at(500));
    ASSERT_TRUE(again);
    r.note(*again, at(500));                       // fed back through the input path
    EXPECT_TRUE(r.due(at(540)));                   // (no new delay)
    r.stop();                                      // the seat went to another VT
    EXPECT_FALSE(r.holding());
    EXPECT_EQ(repeatsBetween(r, 550, 2000), 0);
}

TEST(KeyRepeatTest, TheDelayAndRateCanBeSet) {
    KeyRepeat r;
    r.setConfig({ms(250), ms(50)});
    r.note(key(30, 1), at(0));
    EXPECT_FALSE(r.due(at(249)));
    EXPECT_TRUE(r.due(at(250)));
    EXPECT_FALSE(r.due(at(290)));
    EXPECT_TRUE(r.due(at(300)));
}

// A tap, and the loop kept from reading its release: not a held key.
TEST(KeyRepeatTest, APauseIsntAHeldKey) {
    KeyRepeat r;
    HeldForSure sure;
    EXPECT_TRUE(sure.ask(at(0)));
    r.note(key(32, 1), at(10));                    // d
    EXPECT_TRUE(sure.ask(at(16)));
    EXPECT_FALSE(sure.ask(at(700)));               // (its release is still unread)
    r.note(key(32, 0), at(701));
    EXPECT_TRUE(sure.ask(at(750)));
    EXPECT_FALSE(r.due(at(750)));
}

// A remote desktop's key: read in the round after the pause, handled after the next one's repeats.
TEST(KeyRepeatTest, AReleaseThatComesAFewRoundsLateStillCounts) {
    KeyRepeat r;
    HeldForSure sure;
    EXPECT_TRUE(sure.ask(at(0)));
    r.note(key(45, 1), at(10));
    EXPECT_FALSE(sure.ask(at(700)));
    EXPECT_FALSE(sure.ask(at(701)));               // (the late timer, at once again)
    EXPECT_FALSE(sure.ask(at(716)));
    r.note(key(45, 0), at(717));
    EXPECT_FALSE(sure.ask(at(732)));
    EXPECT_TRUE(sure.ask(at(750)));
    EXPECT_FALSE(r.due(at(750)));
    EXPECT_TRUE(sure.ask(at(766)));
}

// Every round slow: a held key repeats all the same.
TEST(KeyRepeatTest, ASlowLoopStillRepeats) {
    KeyRepeat r;
    HeldForSure sure;
    r.note(key(14, 1), at(0));
    int n = 0;
    for (int t = 0; t <= 4000; t += 200) if (sure.ask(at(t)) && r.due(at(t))) ++n;
    EXPECT_GE(n, 7);
}

}  // namespace fbx::xserver
