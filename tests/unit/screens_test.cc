// SPDX-License-Identifier: MIT
#include "xserver/screens.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::screens;

TEST(Screens, WhatWasChosenIsReadBack) {
    for (Show show : {Show::Both, Show::Same, Show::Laptop, Show::Monitor})
        for (bool main : {false, true})
            for (bool left : {false, true}) {
                const Choice c{show, main, left};
                EXPECT_EQ(c, parse(words(c))) << words(c);
            }
    EXPECT_EQ(Choice{}, parse(""));
    EXPECT_EQ(Choice{}, parse("bothmain leftover"));
}

TEST(Screens, ThereIsAlwaysOneLit) {
    for (const char* chosen : {"both", "same", "laptop", "monitor", "both main left"})
        for (bool there : {false, true})
            for (bool shut : {false, true}) {
                const Use u = use(parse(chosen), there, shut);
                EXPECT_TRUE(u.laptop || (u.monitor && there)) << chosen;
                if (there && shut) { EXPECT_FALSE(u.laptop) << chosen; EXPECT_TRUE(u.monitor) << chosen; }
            }
}

TEST(Screens, WhichIsFirstAndWhereTheOtherIs) {
    EXPECT_EQ((Use{}), use(parse("both"), true, false));
    EXPECT_EQ((Use{.second_left = true}), use(parse("both left"), true, false));
    EXPECT_EQ((Use{.monitor_first = true, .second_left = true}), use(parse("both main"), true, false)) << "the laptop is left of it";
    EXPECT_EQ((Use{.monitor_first = true}), use(parse("both main left"), true, false));
    EXPECT_TRUE(use(parse("same main"), true, false).same);
}
