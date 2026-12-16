#include "xserver/surface_coverage.h"

#include <gtest/gtest.h>

#include <random>

using namespace fbx::xserver;

namespace {
struct Picture {
    int32_t w, h;
    std::vector<uint32_t> px;
    Picture(int32_t w_, int32_t h_) : w(w_), h(h_), px(static_cast<size_t>(w_) * static_cast<size_t>(h_), 0x00ffffffu) {}
    uint32_t& at(int32_t x, int32_t y) { return px[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]; }
    void show(SurfaceCoverage& c, const PixelRect& changed) {
        const PixelRect r = c.tiles(changed);
        if (!r.empty()) c.update(r, &at(r.x0, r.y0), static_cast<size_t>(w));
    }
};
bool covers(const SurfaceCoverage& c, int32_t x, int32_t y) {
    int n = 0;
    for (const PixelRect& r : c.rects()) n += x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
    EXPECT_LE(n, 1) << "drawn twice at " << x << "," << y;
    return n > 0;
}
}

TEST(SurfaceCoverage, AllOfItUntilLookedAt) {
    SurfaceCoverage c;
    c.resize(100, 50);
    ASSERT_EQ(1u, c.rects().size());
    EXPECT_EQ((PixelRect{0, 0, 100, 50}), c.rects()[0]);
}

TEST(SurfaceCoverage, OnlyWhatShows) {
    Picture p(1920, 1080);
    SurfaceCoverage c;
    c.resize(p.w, p.h);
    for (int32_t y = 1010; y < 1070; ++y)
        for (int32_t x = 14; x < 1906; ++x) p.at(x, y) = 0x01000000u;   // barely there, but there
    p.show(c, {0, 0, p.w, p.h});
    ASSERT_EQ(1u, c.rects().size());
    EXPECT_EQ((PixelRect{0, 992, 1920, 1080}), c.rects()[0]);
    // Gone again, as told in two parts.
    std::ranges::fill(p.px, 0u);
    p.show(c, {14, 1010, 900, 1070});
    EXPECT_TRUE(covers(c, 1000, 1050));
    p.show(c, {900, 1010, 1906, 1070});
    EXPECT_TRUE(c.rects().empty());
}

// A change in part of a tile doesn't lose the rest of it.
TEST(SurfaceCoverage, TheRestOfATileStays) {
    Picture p(100, 100);
    SurfaceCoverage c;
    c.resize(p.w, p.h);
    p.at(33, 33) = p.at(60, 60) = 0xff000000u;
    p.show(c, {0, 0, 100, 100});
    p.at(60, 60) = 0;
    p.show(c, {60, 60, 61, 61});
    EXPECT_TRUE(covers(c, 33, 33));
    p.at(99, 99) = 0x80000000u;   // the last, narrower, tile
    p.show(c, {99, 99, 500, 500});
    EXPECT_TRUE(covers(c, 99, 99));
    EXPECT_FALSE(covers(c, 5, 5));
}

// Whatever changes, every pixel that shows is in exactly one piece.
TEST(SurfaceCoverage, NothingThatShowsIsMissed) {
    std::mt19937 rnd(7);
    const auto upto = [&](int32_t n) { return static_cast<int32_t>(rnd() % static_cast<uint32_t>(n)); };
    Picture p(333, 217);
    SurfaceCoverage c;
    c.resize(p.w, p.h);
    p.show(c, {0, 0, p.w, p.h});
    for (int i = 0; i < 400; ++i) {
        PixelRect r{upto(p.w), upto(p.h), 0, 0};
        r.x1 = std::min(p.w, r.x0 + 1 + upto(90));
        r.y1 = std::min(p.h, r.y0 + 1 + upto(90));
        const uint32_t v = rnd() % 3 ? 0u : 0x40000000u;
        for (int32_t y = r.y0; y < r.y1; ++y)
            for (int32_t x = r.x0; x < r.x1; ++x) p.at(x, y) = v;
        p.show(c, r);
        for (int32_t y = 0; y < p.h; ++y)
            for (int32_t x = 0; x < p.w; ++x)
                if (const bool drawn = covers(c, x, y); p.at(x, y) >> 24) ASSERT_TRUE(drawn) << i << ": " << x << "," << y;
    }
}

TEST(SurfaceCoverage, TooManyPiecesIsTheWhole) {
    Picture p(1024, 1024);
    SurfaceCoverage c;
    c.resize(p.w, p.h);
    for (int32_t y = 0; y < p.h; y += 64)
        for (int32_t x = 0; x < p.w; x += 64) p.at(x, y) = 0xff000000u;
    p.show(c, {0, 0, p.w, p.h});
    ASSERT_EQ(1u, c.rects().size());
    EXPECT_EQ((PixelRect{0, 0, 1024, 1024}), c.rects()[0]);
}
