// Pure pfctl status parsing.

#include "xserver/firewall.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::firewall;

TEST(Firewall, ParsesEnabledStatus) {
    EXPECT_TRUE(parseEnabled("Status: Enabled for 0 days 01:23:45\n  Debug: Urgent\n"));
    EXPECT_FALSE(parseEnabled("Status: Disabled\n"));
    EXPECT_FALSE(parseEnabled(""));                       // unprivileged → empty
}

TEST(Firewall, KnowsWhetherItsOnOrSaysItDoesnt) {
    const auto is = [](Known k, bool on, bool sure) { return k.on == on && k.sure == sure; };
    EXPECT_TRUE(is(known("Status: Enabled for 0 days\n", true, -1, false), true, true));    // pfctl told
    EXPECT_TRUE(is(known("Status: Disabled\n", true, 1, true), false, true));
    EXPECT_TRUE(is(known("", false, -1, true), false, true));                                // no pf in the kernel
    EXPECT_TRUE(is(known("", true, 1, false), true, true));                                  // on since the computer started
    EXPECT_TRUE(is(known("", true, 0, true), false, true));                                  // turned off elsewhere
    EXPECT_TRUE(is(known("", true, -22, false), false, false));                              // an older helper
    EXPECT_TRUE(is(known("", true, -1000, true), true, false));                              // none: as it was set here
}

TEST(Firewall, CountsRuleLines) {
    EXPECT_EQ(countRules("block drop in all\npass out all\n"), 2u);
    EXPECT_EQ(countRules(""), 0u);
    EXPECT_EQ(countRules("\n  \n\t\n"), 0u);              // blank lines don't count
    EXPECT_EQ(countRules("pass in quick on lo0 all"), 1u); // no trailing newline
}
