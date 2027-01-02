// A desktop started by hand opens for the account that started it and nobody else; one that
// xsessiond starts, for whoever signs in.
#include "xserver/desktop_owner.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::owner;

TEST(DesktopOwner, StartedByHandItIsItsOwnersAlone) {
    EXPECT_TRUE(mayOpen(false, 1001, 1001));
    EXPECT_FALSE(mayOpen(false, 1002, 1001));
    EXPECT_FALSE(mayOpen(false, 0, 1001));             // root neither: it'd be 1001's desktop
    EXPECT_FALSE(mayOpen(false, 1001, 0));
    EXPECT_FALSE(mayOpen(false, std::nullopt, 1001));  // no such account
}

TEST(DesktopOwner, HandedOverItIsWhoeversSignsIn) {
    EXPECT_TRUE(mayOpen(true, 1002, 0));
    EXPECT_TRUE(mayOpen(true, std::nullopt, 0));       // (xsessiond is the one to say no)
}

TEST(DesktopOwner, OnlyTheOwnerIsOffered) {
    EXPECT_TRUE(isOffered(false, "1001", 1001));
    for (const char* other : {"1002", "0", "", "01001", "1001x", "-1"}) EXPECT_FALSE(isOffered(false, other, 1001)) << other;
    EXPECT_TRUE(isOffered(true, "1002", 0));
}

TEST(DesktopOwner, AccountsByName) {
    EXPECT_EQ(numberOf("root"), 0u);
    EXPECT_EQ(numberOf("no-such-account-here"), std::nullopt);
    EXPECT_EQ(numberOf(""), std::nullopt);
}
