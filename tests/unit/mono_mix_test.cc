// Mono Audio: both ears hear both channels; the balance only turns a side down.
#include "xserver/mono_mix.h"

#include <gtest/gtest.h>

#include <array>

using fbx::xserver::monoMix;

namespace {
std::array<int32_t, 2> mix(int32_t l, int32_t r, uint32_t balance) {
    std::array<int32_t, 2> f{l, r};
    monoMix(f.data(), 1, balance);
    return f;
}
using F = std::array<int32_t, 2>;
}  // namespace

TEST(MonoMix, BothEarsGetBothChannels) {
    EXPECT_EQ(mix(1000, 0, 50), (F{500, 500}));
    EXPECT_EQ(mix(0, 1000, 50), (F{500, 500}));
    EXPECT_EQ(mix(600, 600, 50), (F{600, 600})) << "as loud as it was";
}

TEST(MonoMix, BalanceTurnsOneSideDown) {
    EXPECT_EQ(mix(1000, 1000, 0), (F{1000, 0}));
    EXPECT_EQ(mix(1000, 1000, 100), (F{0, 1000}));
    EXPECT_EQ(mix(1000, 1000, 75), (F{500, 1000}));
    EXPECT_EQ(mix(1000, 1000, 900), (F{0, 1000})) << "out of range";
}

TEST(MonoMix, LoudStreamsTogetherDontOverflow) {
    const int32_t big = 2'000'000'000;
    EXPECT_EQ(mix(big, big, 50), (F{big, big}));
    EXPECT_EQ(mix(-big, -big, 50), (F{-big, -big}));
}
