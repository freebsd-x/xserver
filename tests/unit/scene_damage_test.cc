// What's drawn again when something on the screen changes (xserver/scene_damage.h).
#include "xserver/scene_damage.h"
#include <gtest/gtest.h>
#include <random>

using namespace fbx::xserver;

namespace {
constexpr int W = 1000, H = 800;
SceneItem window(uint32_t id, int x, int y, int w, int h) {
    SceneItem it;
    it.id = id;
    it.x = float(x); it.y = float(y); it.w = float(w); it.h = float(h);
    it.bounds = {x - 30, y - 58, x + w + 30, y + h + 30};
    return it;
}
const PixelRect kAll{0, 0, W, H};
bool covers(const DamageRegion& d, int x, int y) {
    for (const auto& r : d.rects())
        if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) return true;
    return false;
}
}  // namespace

TEST(DamageRegion, HoldsEverythingAddedInAFewApartRects) {
    std::mt19937 rng(3);
    for (int round = 0; round < 300; ++round) {
        DamageRegion d;
        std::vector<PixelRect> added;
        for (int i = 0; i < 12; ++i) {
            const int x = int(rng() % 900), y = int(rng() % 700);
            added.push_back({x, y, x + 1 + int(rng() % 90), y + 1 + int(rng() % 90)});
            d.add(added.back());
        }
        ASSERT_LE(d.rects().size(), DamageRegion::kMax);
        for (const auto& a : added)
            for (auto [x, y] : {std::pair{a.x0, a.y0}, {a.x1 - 1, a.y1 - 1}, {a.x0, a.y1 - 1}, {a.x1 - 1, a.y0}})
                ASSERT_TRUE(covers(d, x, y));
        for (size_t i = 0; i < d.rects().size(); ++i)
            for (size_t j = 0; j < i; ++j) ASSERT_FALSE(d.rects()[i].intersects(d.rects()[j]));
    }
}

TEST(DamageRegion, NothingAddedIsNothing) {
    DamageRegion d;
    d.add({5, 5, 5, 9});
    EXPECT_TRUE(d.empty());
}

TEST(SceneTracker, TheFirstFrameIsWhole) {
    SceneTracker t;
    EXPECT_EQ(std::vector{kAll}, t.update({window(1, 100, 100, 200, 200)}, W, H).rects());
    EXPECT_TRUE(t.update({window(1, 100, 100, 200, 200)}, W, H).empty());
    t.reset();
    EXPECT_EQ(std::vector{kAll}, t.update({window(1, 100, 100, 200, 200)}, W, H).rects());
}

TEST(SceneTracker, NewContentIsOnlyThat) {
    SceneTracker t;
    auto w = window(1, 100, 100, 200, 200);
    (void)t.update({w}, W, H);
    w.content = {110, 110, 130, 120};
    EXPECT_EQ((std::vector<PixelRect>{{110, 110, 130, 120}}), t.update({w}, W, H).rects());
    w.content = {990, 790, 1200, 1200};   // partly off the screen
    EXPECT_EQ((std::vector<PixelRect>{{990, 790, W, H}}), t.update({w}, W, H).rects());
    w.content = {};
    EXPECT_TRUE(t.update({w}, W, H).empty());
}

TEST(SceneTracker, OnlyThePartsThatChangedOfItsContent) {
    SceneTracker t;
    auto w = window(1, 100, 100, 600, 600);
    (void)t.update({w}, W, H);
    w.content = {110, 110, 690, 690};
    w.parts = {{110, 110, 130, 120}, {670, 680, 690, 690}};
    EXPECT_EQ(w.parts, t.update({w}, W, H).rects());
    w.x += 10;                            // moved as well: all of it, where it was and is
    w.bounds = {110, 100, 710, 700};
    EXPECT_TRUE(covers(t.update({w}, W, H), 400, 400));
}

TEST(SceneTracker, AMovedWindowIsWhereItWasAndIs) {
    SceneTracker t;
    (void)t.update({window(1, 100, 100, 100, 100), window(2, 500, 500, 50, 50)}, W, H);
    auto d = t.update({window(1, 600, 100, 100, 100), window(2, 500, 500, 50, 50)}, W, H);
    EXPECT_TRUE(covers(d, 70, 42));
    EXPECT_TRUE(covers(d, 729, 229));
    EXPECT_FALSE(covers(d, 500, 520));
}

TEST(SceneTracker, OpenedClosedAndRelabelled) {
    SceneTracker t;
    auto a = window(1, 100, 100, 100, 100), b = window(2, 500, 400, 100, 100);
    (void)t.update({a}, W, H);
    EXPECT_EQ(std::vector{b.bounds}, t.update({a, b}, W, H).rects());
    b.title = "Notes";
    EXPECT_EQ(std::vector{b.bounds}, t.update({a, b}, W, H).rects());
    b.focused = true;
    EXPECT_EQ(std::vector{b.bounds}, t.update({a, b}, W, H).rects());
    b.opacity = 0.5f;
    EXPECT_EQ(std::vector{b.bounds}, t.update({a, b}, W, H).rects());
    EXPECT_EQ(std::vector{b.bounds}, t.update({a}, W, H).rects());
}

TEST(SceneTracker, AnotherOrderIsWhole) {
    SceneTracker t;
    auto a = window(1, 100, 100, 100, 100), b = window(2, 150, 150, 100, 100);
    (void)t.update({a, b}, W, H);
    EXPECT_EQ(std::vector{kAll}, t.update({b, a}, W, H).rects());
    EXPECT_TRUE(t.update({b, a}, W, H).empty());
}
