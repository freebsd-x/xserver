// Sticky, slow and bounce keys (xserver/key_filters.h).

#include "xserver/key_filters.h"
#include <gtest/gtest.h>

using fbx::xserver::KeyFilters;
using Key = KeyFilters::Key;
using namespace std::chrono_literals;

namespace {
constexpr uint32_t kShift = 42, kCtrl = 29, kA = 30, kB = 48;
const auto t0 = KeyFilters::Clock::time_point{} + 1h;

struct Typist {
    KeyFilters f;
    KeyFilters::Clock::time_point now = t0;
    std::vector<Key> out;
    void press(uint32_t k)   { add(f.feed({k, true}, now)); }
    void release(uint32_t k) { add(f.feed({k, false}, now)); }
    void tap(uint32_t k)     { press(k); release(k); }
    void wait(std::chrono::milliseconds d) { now += d; add(f.due(now)); }
    void add(const std::vector<Key>& ks) { out.insert(out.end(), ks.begin(), ks.end()); }
};
}  // namespace

TEST(KeyFilters, OffPassesEverything) {
    Typist t;
    t.tap(kA);
    EXPECT_EQ(t.out, (std::vector<Key>{{kA, true}, {kA, false}}));
}

TEST(KeyFilters, StickyShiftTappedAloneHoldsForTheNextKey) {
    Typist t; t.f.configure({.sticky = true});
    t.tap(kShift);
    EXPECT_EQ(t.out, (std::vector<Key>{{kShift, true}}));   // still down
    t.tap(kA);
    EXPECT_EQ(t.out, (std::vector<Key>{{kShift, true}, {kA, true}, {kA, false}, {kShift, false}}));
    t.out.clear();
    t.tap(kB);   // only the one key
    EXPECT_EQ(t.out, (std::vector<Key>{{kB, true}, {kB, false}}));
}

TEST(KeyFilters, StickyCtrlAndShiftTogether) {
    Typist t; t.f.configure({.sticky = true});
    t.tap(kCtrl); t.tap(kShift); t.tap(kA);
    EXPECT_EQ(t.out.size(), 6u);   // Ctrl, Shift down; A; both up
    EXPECT_EQ(t.out[2], (Key{kA, true}));
    EXPECT_FALSE(t.f.held(kCtrl));
    EXPECT_FALSE(t.f.held(kShift));
}

TEST(KeyFilters, StickyTappedTwiceLocksUntilAThirdTap) {
    Typist t; t.f.configure({.sticky = true});
    t.tap(kShift); t.tap(kShift);
    t.tap(kA); t.tap(kB);
    EXPECT_EQ(t.out, (std::vector<Key>{{kShift, true}, {kA, true}, {kA, false}, {kB, true}, {kB, false}}));
    t.tap(kShift);
    EXPECT_EQ(t.out.back(), (Key{kShift, false}));
    EXPECT_FALSE(t.f.held(kShift));
}

TEST(KeyFilters, StickyShiftHeldForAKeyWorksAsUsual) {
    Typist t; t.f.configure({.sticky = true});
    t.press(kShift); t.tap(kA); t.release(kShift);
    EXPECT_EQ(t.out, (std::vector<Key>{{kShift, true}, {kA, true}, {kA, false}, {kShift, false}}));
    EXPECT_FALSE(t.f.held(kShift));
}

TEST(KeyFilters, TurningStickyOffLetsALatchedModifierGo) {
    Typist t; t.f.configure({.sticky = true});
    t.tap(kShift);
    t.f.configure({});
    t.tap(kA);
    EXPECT_EQ(t.out.back(), (Key{kA, false}));
    EXPECT_NE(std::find(t.out.begin(), t.out.end(), Key{kShift, false}), t.out.end());
}

TEST(KeyFilters, SlowKeyHeldLongEnoughCounts) {
    Typist t; t.f.configure({.slow = true, .delay = 300ms});
    t.press(kA);
    EXPECT_TRUE(t.out.empty());
    t.wait(200ms);
    EXPECT_TRUE(t.out.empty());
    t.wait(150ms);
    EXPECT_EQ(t.out, (std::vector<Key>{{kA, true}}));
    t.release(kA);
    EXPECT_EQ(t.out, (std::vector<Key>{{kA, true}, {kA, false}}));
}

TEST(KeyFilters, SlowKeyLetGoTooSoonNeverHappened) {
    Typist t; t.f.configure({.slow = true, .delay = 300ms});
    t.press(kA); t.wait(100ms); t.release(kA); t.wait(500ms);
    EXPECT_TRUE(t.out.empty());
    EXPECT_FALSE(t.f.nextDue());
}

TEST(KeyFilters, SlowKeysNextDue) {
    Typist t; t.f.configure({.slow = true, .delay = 300ms});
    t.press(kA);
    ASSERT_TRUE(t.f.nextDue());
    EXPECT_EQ(*t.f.nextDue(), t0 + 300ms);
}

TEST(KeyFilters, BounceDropsAQuickSecondPress) {
    Typist t; t.f.configure({.bounce = true, .delay = 300ms});
    t.tap(kA); t.wait(100ms); t.tap(kA);
    EXPECT_EQ(t.out, (std::vector<Key>{{kA, true}, {kA, false}}));
    t.wait(400ms); t.tap(kA);
    EXPECT_EQ(t.out.size(), 4u);
}

TEST(KeyFilters, BounceLetsOtherKeysThrough) {
    Typist t; t.f.configure({.bounce = true, .delay = 300ms});
    t.tap(kA); t.tap(kB);
    EXPECT_EQ(t.out.size(), 4u);
}

TEST(KeyFilters, AllThreeTogether) {
    Typist t; t.f.configure({.sticky = true, .slow = true, .bounce = true, .delay = 200ms});
    t.press(kShift); t.wait(250ms); t.release(kShift);   // Shift, held long enough: latched
    t.press(kA); t.wait(250ms); t.release(kA);
    EXPECT_EQ(t.out, (std::vector<Key>{{kShift, true}, {kA, true}, {kA, false}, {kShift, false}}));
}

TEST(ModifierKeys, HeldTillBothAreLetGo) {
    fbx::xserver::ModifierKeys m;
    EXPECT_EQ(m.key(42, true), 1u);
    EXPECT_EQ(m.key(54, true), 1u);
    EXPECT_EQ(m.key(30, true), 1u);      // (another key changes nothing)
    EXPECT_EQ(m.key(42, false), 1u) << "the right one is still down";
    EXPECT_EQ(m.key(97, true), 3u);
    EXPECT_EQ(m.key(54, false), 2u);
    EXPECT_EQ(m.key(29, false), 2u);     // (never pressed here)
    EXPECT_EQ(m.key(97, false), 0u);
    EXPECT_EQ(m.key(100, true), 4u);
    EXPECT_EQ(m.key(125, true), 12u);
}
