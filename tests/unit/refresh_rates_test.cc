#include <gtest/gtest.h>
#include "xserver/refresh_rates.h"

#include <tuple>

using namespace fbx::xserver::refresh;
using Rates = std::vector<uint32_t>;

TEST(RefreshRates, ThoseOfItsSizeSlowestFirst) {
    const std::vector<Mode> modes{{2560, 1440, 144}, {2560, 1440, 60}, {2560, 1440, 165}, {2560, 1440, 144},
                                  {1920, 1080, 240}, {2560, 1440, 30, true}, {2560, 1440, 0}};
    EXPECT_EQ(offered(modes, 2560, 1440), (Rates{60, 144, 165}));
    EXPECT_EQ(offered(modes, 800, 600), Rates{});
}

TEST(RefreshRates, TwoAlmostTheSameAreOneChoice) {
    const std::vector<Mode> modes{{1, 1, 60}, {1, 1, 59}, {1, 1, 119}, {1, 1, 120}, {1, 1, 50}};
    EXPECT_EQ(offered(modes, 1, 1), (Rates{50, 60, 120}));
}

TEST(RefreshRates, TheExactModeBeforeOneNearIt) {
    const std::vector<Mode> modes{{1, 1, 59}, {1, 1, 60}, {1, 1, 143}, {2, 2, 75}, {1, 1, 100, true}};
    EXPECT_EQ(find(modes, 1, 1, 60), 1);
    EXPECT_EQ(find(modes, 1, 1, 144), 2);
    EXPECT_EQ(find(modes, 1, 1, 75), -1);      // another size's
    EXPECT_EQ(find(modes, 1, 1, 100), -1);     // interlaced
}

// The sizes a TV offers to choose from: the largest first, each at its rates, fastest first.
TEST(RefreshRates, EverySizeLargestFirst) {
    const std::vector<Mode> modes{{1920, 1080, 60}, {2560, 1440, 60}, {1920, 1080, 50}, {3840, 2160, 24}, {3840, 2160, 30},
                                  {4096, 2160, 30}, {1920, 1080, 120}, {1920, 1080, 30, true}, {3840, 2160, 29}, {640, 480, 0}};
    const auto all = sizes(modes);
    std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> got;
    for (const auto& m : all) got.emplace_back(m.width, m.height, m.hz);
    const decltype(got) want{{4096, 2160, 30}, {3840, 2160, 30}, {3840, 2160, 24}, {2560, 1440, 60},
                             {1920, 1080, 120}, {1920, 1080, 60}, {1920, 1080, 50}};
    EXPECT_EQ(got, want);
}
