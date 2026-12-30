// SPDX-License-Identifier: MIT
#include "xserver/pin.h"

#include <gtest/gtest.h>

namespace pin = fbx::xserver::pin;
using pin::May;

TEST(Pin, DigitsOnlyFourToTwelve) {
    EXPECT_TRUE(pin::valid("1234"));
    EXPECT_TRUE(pin::valid("123456"));
    EXPECT_TRUE(pin::valid("123456789012"));
    EXPECT_FALSE(pin::valid("123"));
    EXPECT_FALSE(pin::valid("1234567890123"));
    EXPECT_FALSE(pin::valid("12a4"));
    EXPECT_FALSE(pin::valid("12 34"));
    EXPECT_FALSE(pin::valid(""));
    EXPECT_FALSE(pin::valid(std::string_view("12\0" "34", 5)));
}

TEST(Pin, KeptAsASlowSaltedHash) {
    const std::string h = pin::hash("482915");
    ASSERT_FALSE(h.empty());
    EXPECT_EQ(h.rfind("$6$rounds=100000$", 0), 0u) << h;
    EXPECT_EQ(h.find("482915"), std::string::npos);
    EXPECT_TRUE(pin::matches("482915", h));
    EXPECT_FALSE(pin::matches("482916", h));
    EXPECT_FALSE(pin::matches("4829150", h));
    EXPECT_FALSE(pin::matches("", h));
    // Each time a new salt: the same PIN twice isn't the same line.
    EXPECT_NE(h, pin::hash("482915"));
    // Not a PIN, nothing kept; a hash that isn't one of ours matches nothing.
    EXPECT_TRUE(pin::hash("12ab").empty());
    EXPECT_FALSE(pin::matches("482915", ""));
    EXPECT_FALSE(pin::matches("482915", "*"));
    EXPECT_FALSE(pin::matches("482915", "$1$abcdefgh$"));
}

TEST(Pin, TheFileOneLineEach) {
    std::string f;
    EXPECT_EQ(pin::entry("123456", "$6$x$a"), "6:$6$x$a");
    f = pin::with(f, "sam", pin::entry("123456", "$6$x$a"));
    f = pin::with(f, "alex", pin::entry("1234", "$6$y$b"));
    EXPECT_EQ(f, "sam:6:$6$x$a\nalex:4:$6$y$b\n");
    ASSERT_TRUE(pin::of(f, "sam"));
    EXPECT_EQ(pin::of(f, "sam")->hash, "$6$x$a");
    EXPECT_EQ(pin::of(f, "sam")->digits, 6u);
    EXPECT_EQ(pin::of(f, "alex")->digits, 4u);
    EXPECT_FALSE(pin::of(f, "sa"));
    EXPECT_FALSE(pin::of(f, "cara"));
    f = pin::with(f, "sam", "12:$6$z$c");                    // changed
    EXPECT_EQ(f, "alex:4:$6$y$b\nsam:12:$6$z$c\n");
    EXPECT_EQ(pin::of(f, "sam")->digits, 12u);
    f = pin::with(f, "alex", "");                            // removed
    EXPECT_EQ(f, "sam:12:$6$z$c\n");
    EXPECT_FALSE(pin::of(f, "alex"));
    // A line that doesn't read right is as none.
    for (const char* bad : {"sam:$6$x$a", "sam:3:$6$x$a", "sam:13:$6$x$a", "sam:x:$6$x$a", "sam:6:", "sam::$6$x$a", "sam:123:$6$"})
        EXPECT_FALSE(pin::of(bad, "sam")) << bad;
    // A file without its last line break, and blank lines, still read and kept tidy.
    EXPECT_EQ(pin::of("\nsam:5:$6$q$r", "sam")->hash, "$6$q$r");
    EXPECT_EQ(pin::with("\nsam:h\n\n", "alex", "i"), "sam:h\nalex:i\n");
    EXPECT_FALSE(pin::fitLogin("a:b"));
    EXPECT_FALSE(pin::fitLogin("a\nb"));
    EXPECT_FALSE(pin::fitLogin(""));
    EXPECT_TRUE(pin::fitLogin("sam"));
}

TEST(Pin, ThePasswordFirstAfterARestart) {
    pin::Gate g;
    EXPECT_EQ(g.ask(false, 1000).may, May::NotSet);
    EXPECT_EQ(g.ask(true, 1000).may, May::AfterRestart);
    g.passwordGiven(1000);
    EXPECT_EQ(g.ask(true, 1001).may, May::Yes);
    EXPECT_EQ(g.ask(false, 1001).may, May::NotSet);
}

TEST(Pin, FiveWrongThenThePassword) {
    pin::Gate g;
    g.passwordGiven(1000);
    time_t t = 2000;
    const unsigned waits[] = {1, 2, 4, 8};
    for (unsigned w : waits) {
        ASSERT_EQ(g.ask(true, t).may, May::Yes);
        g.tried(false, t);
        const auto v = g.ask(true, t);
        ASSERT_EQ(v.may, May::Wait);
        EXPECT_EQ(v.wait_s, w);
        EXPECT_EQ(g.ask(true, t + w - 1).may, May::Wait);
        t += w;
    }
    ASSERT_EQ(g.ask(true, t).may, May::Yes);
    g.tried(false, t);                                       // the fifth
    EXPECT_EQ(g.ask(true, t).may, May::TooManyWrong);
    EXPECT_EQ(g.ask(true, t + 3600).may, May::TooManyWrong); // waiting doesn't bring it back
    g.passwordGiven(t + 10);
    EXPECT_EQ(g.ask(true, t + 10).may, May::Yes);
    EXPECT_EQ(g.wrong(), 0u);
}

TEST(Pin, ARightOneClearsTheWrongOnes) {
    pin::Gate g;
    g.passwordGiven(1000);
    g.tried(false, 1000);
    g.tried(false, 1001);
    g.tried(true, 1010);
    EXPECT_EQ(g.wrong(), 0u);
    EXPECT_EQ(g.ask(true, 1010).may, May::Yes);
}

TEST(Pin, ThePasswordOnceAWeek) {
    pin::Gate g;
    g.passwordGiven(1000);
    g.tried(true, 1000 + 6 * 24 * 3600);                     // using the PIN doesn't renew it
    EXPECT_EQ(g.ask(true, 1000 + 7 * 24 * 3600 - 1).may, May::Yes);
    EXPECT_EQ(g.ask(true, 1000 + 7 * 24 * 3600).may, May::AWeek);
    g.passwordGiven(1000 + 8 * 24 * 3600);
    EXPECT_EQ(g.ask(true, 1000 + 8 * 24 * 3600).may, May::Yes);
}

TEST(Pin, AClockSetFarBackIsntAWayRound) {
    pin::Gate g;
    g.passwordGiven(100000);
    EXPECT_EQ(g.ask(true, 100000 - 3600).may, May::Yes);           // an hour: the clock corrected
    EXPECT_EQ(g.ask(true, 100000 - 2 * 24 * 3600).may, May::AWeek); // days: the password
}

TEST(Pin, EachPersonTheirOwn) {
    pin::Gates all;
    all.of("sam").passwordGiven(1000);
    EXPECT_EQ(all.of("sam").ask(true, 1001).may, May::Yes);
    EXPECT_EQ(all.of("alex").ask(true, 1001).may, May::AfterRestart);
    all.forget("sam");
    EXPECT_EQ(all.of("sam").ask(true, 1001).may, May::AfterRestart);
}

TEST(Pin, SaysWhy) {
    EXPECT_STREQ(pin::why(May::AfterRestart), "Your password is needed after a restart.");
    EXPECT_STRNE(pin::why(May::TooManyWrong), "");
    EXPECT_STRNE(pin::why(May::AWeek), "");
    EXPECT_STREQ(pin::why(May::Yes), "");
}

TEST(Pin, TheAnswerCarriesWhyAndHowLong) {
    EXPECT_EQ(pin::answer({May::Yes, 0}, 6), pin::kMayTry + 6);
    EXPECT_EQ(pin::digitsOf(pin::answer({May::Yes, 0}, 6)), 6u);
    EXPECT_EQ(pin::digitsOf(pin::kRight), 0u);
    EXPECT_EQ(pin::digitsOf(pin::answer({May::AWeek, 0})), 0u);
    for (May m : {May::NotSet, May::AfterRestart, May::TooManyWrong, May::AWeek, May::Wait}) {
        const int32_t r = pin::answer({m, 4});
        EXPECT_LT(r, 0);
        const auto v = pin::fromAnswer(r);
        EXPECT_EQ(v.may, m);
        EXPECT_EQ(v.wait_s, 4u);
    }
    EXPECT_EQ(pin::fromAnswer(pin::answer({May::Wait, 100000})).wait_s, 0xffffu);
    EXPECT_EQ(pin::fromAnswer(pin::kRight).may, May::Yes);
    EXPECT_EQ(pin::fromAnswer(-0x7fff0000).may, May::NotSet);         // (nothing we send)
    EXPECT_EQ(pin::fromAnswer(INT32_MIN).may, May::NotSet);
}
