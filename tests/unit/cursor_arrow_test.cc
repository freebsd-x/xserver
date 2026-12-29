// The pointer arrow (cursor_glyphs.cc): a whole arrow, white on top of its outline
// and shadow, inside its 64x64 picture at every scale.
#include "xserver/cursor_glyphs.h"
#include "xserver/cursor_picture.h"
#include <gtest/gtest.h>
#include <cmath>
#include <vector>

using namespace fbx::xserver;

namespace {

constexpr uint32_t kSize = 64;

struct Arrow {
    std::vector<uint32_t> px = std::vector<uint32_t>(kSize * kSize, 0);
    int32_t hot_x = 0, hot_y = 0;
    float scale;
    explicit Arrow(float s) : scale(s) { DrawArrow(px.data(), kSize, kSize, s, hot_x, hot_y); }
    // The pixel at a point of the arrow's own (unscaled) space.
    uint32_t at(float ax, float ay) const {
        const int x = static_cast<int>(std::floor(hot_x + ax * scale));
        const int y = static_cast<int>(std::floor(hot_y + ay * scale));
        return px.at(static_cast<size_t>(y) * kSize + static_cast<size_t>(x));
    }
    static uint32_t alpha(uint32_t p) { return p >> 24; }
    static uint32_t grey(uint32_t p) { return p & 0xFF; }
};

}  // namespace

TEST(CursorArrow, ItsTailGoesDownAndToTheRight) {
    const Arrow a(1.0f);
    // The tail, right of the notch: white and solid.
    EXPECT_EQ(255u, Arrow::alpha(a.at(8.9f, 20.0f)));
    EXPECT_GE(Arrow::grey(a.at(8.9f, 20.0f)), 250u);
    // Where the old one's shaft ran straight down the left edge: below the notch, nothing white.
    EXPECT_LT(Arrow::grey(a.at(1.5f, 24.0f)) * Arrow::alpha(a.at(1.5f, 24.0f)) / 255u, 100u);
}

TEST(CursorArrow, TheFillIsWhiteOverItsShadow) {
    // (The shadow, offset down and right, lies under most of the arrow: it once greyed it.)
    for (float s : {1.0f, 1.5f, 2.0f}) {
        const Arrow a(s);
        for (const auto& [x, y] : std::vector<std::pair<float, float>>{{2.5f, 8.0f}, {5.0f, 11.0f}, {2.0f, 14.0f}, {8.4f, 19.0f}}) {
            EXPECT_EQ(255u, Arrow::alpha(a.at(x, y))) << s << " at " << x << "," << y;
            EXPECT_GE(Arrow::grey(a.at(x, y)), 250u) << s << " at " << x << "," << y;
        }
    }
}

TEST(CursorArrow, ItsOutlineIsDarkAndTheTipIsTheHotspot) {
    const Arrow a(1.0f);
    // Just outside the left edge and just above the tip: dark, not cut off by the picture's edge.
    const uint32_t left = a.px[static_cast<size_t>(a.hot_y + 8) * kSize + static_cast<size_t>(a.hot_x - 1)];
    EXPECT_GE(Arrow::alpha(left), 128u);
    EXPECT_LE(Arrow::grey(left), 60u);
    EXPECT_GE(a.hot_x, 2);
    EXPECT_GE(a.hot_y, 2);
}

TEST(CursorArrow, ItFitsAtEveryScale) {
    for (float s : {0.5f, 1.0f, 1.25f, 1.5f, 2.0f}) {
        const Arrow a(s);
        // The arrow itself (its tail's far corner, 11.5,23) inside the picture.
        EXPECT_LT(a.hot_x + 11.5f * s + 2, static_cast<float>(kSize)) << s;
        EXPECT_LT(a.hot_y + 23.0f * s + 2, static_cast<float>(kSize)) << s;
        EXPECT_EQ(255u, Arrow::alpha(a.at(9.2f, 20.5f))) << s;
    }
}

// A program's own pointer: as it is if there's room, smaller if not; and where it points.
TEST(CursorPicture, FitsWhatTheCardShows) {
    using namespace fbx::xserver::cursorpicture;
    std::vector<uint32_t> small(32 * 32, 0xFFFF0000u);
    small[0] = 0xFF00FF00u;
    const auto same = fitted(small.data(), 32, 32, 32, 32, 32, 0.5, 0.25);
    EXPECT_EQ(0xFF00FF00u, same.pixels[0]);
    EXPECT_EQ(0xFFFF0000u, same.pixels[31]);
    EXPECT_EQ(0u, same.pixels[32]);
    EXPECT_EQ(0u, same.pixels[32 * kSide]);
    EXPECT_EQ(16, same.hot_x);
    EXPECT_EQ(8, same.hot_y);
    std::vector<uint32_t> big(128 * 64, 0x80402010u);
    const auto less = fitted(big.data(), 128, 64, 128, 128, 64, 1.0, 1.0);
    EXPECT_EQ(0x80402010u, less.pixels[63]);
    EXPECT_EQ(0x80402010u, less.pixels[31 * kSide + 63]);
    EXPECT_EQ(0u, less.pixels[32 * kSide]);
    EXPECT_EQ(63, less.hot_x);
    EXPECT_EQ(31, less.hot_y);
    EXPECT_EQ(0, fitted(nullptr, 1, 1, 1, 1, 1, 0, 0).hot_x);
    EXPECT_EQ(0u, fitted(big.data(), 0, 64, 128, 1, 1, 0, 0).pixels[0]);
}

TEST(CursorPicture, EachHasItsOwnNumberAndIsDrawn) {
    using namespace fbx::xserver;
    cursorpicture::Picture a;
    a.pixels[5] = 0xFF123456u;
    a.hot_x = 3;
    const uint32_t first = KeepCursorPicture(a);
    EXPECT_EQ(cursorpicture::kOwnPicture, first & 0xFF);
    EXPECT_EQ(first, KeepCursorPicture(a));
    std::vector<uint32_t> out(64 * 64, 0);
    int32_t x = 0, y = 0;
    DrawCursorShape(first, 1.0f, out.data(), 64, 64, x, y);
    EXPECT_EQ(0xFF123456u, out[5]);
    EXPECT_EQ(3, x);
    a.hot_y = 1;
    EXPECT_NE(first, KeepCursorPicture(a));
}
