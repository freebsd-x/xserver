// What a recording is made of (record_wire.h, sound_line.h).
#include "xserver/record_wire.h"
#include "xserver/sound_line.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::record;

TEST(RecordSize, IsEvenAndNotTooLarge) {
    EXPECT_EQ((Size{1920, 1080}), videoSize(1920, 1080));
    EXPECT_EQ((Size{800, 600}), videoSize(801, 601));
    EXPECT_EQ((Size{4096, 2304}), videoSize(7680, 4320));
    EXPECT_EQ((Size{2048, 4096}), videoSize(4096, 8192));
    EXPECT_EQ((Size{3072, 3072}), videoSize(4096, 4096));       // (no more than H.264 takes)
    EXPECT_EQ((Size{3744, 2496}), videoSize(3840, 2560));
    EXPECT_EQ((Size{3744, 2496}), videoSize(3744, 2496));       // (its own size stays)
    EXPECT_EQ((Size{16, 16}), videoSize(1, 3));
}

TEST(RecordSize, APictureOfAnotherShapeIsWholeAndInTheMiddle) {
    EXPECT_EQ((Place{0, 0, 800, 600}), placeIn({800, 600}, 801, 601));
    EXPECT_EQ((Place{0, 100, 800, 400}), placeIn({800, 600}, 400, 200));
    EXPECT_EQ((Place{200, 0, 400, 600}), placeIn({800, 600}, 400, 600));
    const Place thin = placeIn({800, 600}, 5000, 3);
    EXPECT_GE(thin.h, 2u);
    EXPECT_LE(thin.y + thin.h, 600u);
}

static std::vector<int16_t> of(int16_t v, size_t frames) { return std::vector<int16_t>(frames * 2, v); }

TEST(SoundLine, SoundsAtOnceAreAddedAndPausesAreSilent) {
    SoundLine line(1000, 0);                          // a frame is a millisecond
    line.add(0, 100'000, of(10, 100));                // from 0 to 100
    line.add(1, 150'000, of(5, 100));                 // from 50 to 150
    std::vector<int16_t> out(200 * 2);
    EXPECT_FALSE(line.take(199'000, out));            // not that late yet
    ASSERT_TRUE(line.take(200'000, out));
    EXPECT_EQ(10, out[0]);
    EXPECT_EQ(15, out[60 * 2]);
    EXPECT_EQ(5, out[120 * 2 + 1]);
    EXPECT_EQ(0, out[160 * 2]);
    EXPECT_EQ(200, line.taken());
}

TEST(SoundLine, PiecesALittleEarlyOrLateFollowEachOther) {
    SoundLine line(1000, 0);
    line.add(0, 100'000, of(1, 100));
    line.add(0, 230'000, of(2, 100));                 // 30 late
    line.add(0, 280'000, of(3, 100));                 // 20 early
    std::vector<int16_t> out(300 * 2);
    ASSERT_TRUE(line.take(300'000, out));
    for (size_t f = 0; f < 300; ++f) ASSERT_EQ(static_cast<int16_t>(f / 100 + 1), out[f * 2]) << f;
}

TEST(SoundLine, APauseMovesWhatFollows) {
    SoundLine line(1000, 0);
    line.add(0, 100'000, of(1, 100));
    line.add(0, 900'000, of(2, 100));
    std::vector<int16_t> out(900 * 2);
    ASSERT_TRUE(line.take(900'000, out));
    EXPECT_EQ(0, out[500 * 2]);
    EXPECT_EQ(2, out[850 * 2]);
}

TEST(SoundLine, WhatComesTooLateOrIsTooLoudDoesNoHarm) {
    SoundLine line(1000, 0);
    std::vector<int16_t> out(100 * 2);
    ASSERT_TRUE(line.take(100'000, out));
    line.add(0, 120'000, of(30000, 100));             // 20 to 120: all but 20 of it is past
    line.add(1, 120'000, of(30000, 100));
    ASSERT_TRUE(line.take(200'000, out));
    EXPECT_EQ(32767, out[0]);
    EXPECT_EQ(32767, out[19 * 2]);
    EXPECT_EQ(0, out[20 * 2]);
}
