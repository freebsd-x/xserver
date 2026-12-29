// Unit tests for the pure `pkg upgrade -n` parser.

#include "xserver/pkg_parse.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::pkg;

TEST(PkgParse, TabIndentedUpgradeLine) {
    Upgrade u;
    ASSERT_TRUE(parseLine("\tcurl: 8.1.0 -> 8.2.0", u));
    EXPECT_EQ(u.name, "curl");
    EXPECT_EQ(u.old_ver, "8.1.0");
    EXPECT_EQ(u.new_ver, "8.2.0");
}

TEST(PkgParse, TrailingAnnotationStripped) {
    Upgrade u;
    ASSERT_TRUE(parseLine("\tgit: 2.40.0 -> 2.41.0 [FreeBSD]", u));
    EXPECT_EQ(u.name, "git");
    EXPECT_EQ(u.new_ver, "2.41.0");   // annotation dropped
}

TEST(PkgParse, NonUpgradeLinesRejected) {
    Upgrade u;
    EXPECT_FALSE(parseLine("Updating FreeBSD repository catalogue...", u));
    EXPECT_FALSE(parseLine("Number of packages to be upgraded: 2", u));
    EXPECT_FALSE(parseLine("", u));
    EXPECT_FALSE(parseLine("newpkg: (new) [reason]", u));   // no " -> "
}

TEST(PkgParse, ParsesFullOutputBlock) {
    const char* out =
        "Updating FreeBSD repository catalogue...\n"
        "The following 2 package(s) will be affected:\n"
        "\n"
        "Installed packages to be UPGRADED:\n"
        "\tcurl: 8.1.0 -> 8.2.0\n"
        "\tgit: 2.40.0 -> 2.41.0\n"
        "\n"
        "Number of packages to be upgraded: 2\n";
    auto ups = parseUpgrades(out);
    ASSERT_EQ(ups.size(), 2u);
    EXPECT_EQ(ups[0].name, "curl");
    EXPECT_EQ(ups[1].name, "git");
    EXPECT_EQ(ups[1].old_ver, "2.40.0");
}

TEST(PkgParse, UpToDateYieldsNothing) {
    EXPECT_TRUE(parseUpgrades("Your packages are up to date.\n").empty());
}

TEST(PkgOutdated, ReadsPkgVersionLines) {
    const char* out =
        "tailscale-1.106.4_1                <   needs updating (remote has 1.106.6)\n"
        "py311-pip-23.3.2                   <   needs updating (remote has 24.0)\n";
    auto ups = parseOutdated(out);
    ASSERT_EQ(ups.size(), 2u);
    EXPECT_EQ(ups[0].name, "tailscale");
    EXPECT_EQ(ups[0].old_ver, "1.106.4_1");
    EXPECT_EQ(ups[0].new_ver, "1.106.6");
    EXPECT_EQ(ups[1].name, "py311-pip");           // the name may have dashes
    EXPECT_EQ(ups[1].old_ver, "23.3.2");
    EXPECT_EQ(ups[1].new_ver, "24.0");
}

TEST(PkgOutdated, WithoutTheNewVersion) {
    auto ups = parseOutdated("tailscale-1.106.4_1                <\n");
    ASSERT_EQ(ups.size(), 1u);
    EXPECT_EQ(ups[0].name, "tailscale");
    EXPECT_EQ(ups[0].new_ver, "");
}

TEST(PkgOutdated, OtherLinesAndNewerOnesSkipped) {
    EXPECT_TRUE(parseOutdated("").empty());
    EXPECT_TRUE(parseOutdated("pkg: No package database installed.\n").empty());
    EXPECT_TRUE(parseOutdated("curl-8.2.0   >   succeeds index (index has 8.1.0)\n").empty());
    EXPECT_TRUE(parseOutdated("curl-8.2.0   =   up-to-date with index\n").empty());
}

// With /usr/ports on the computer, pkg compares with that unless told otherwise.
TEST(PkgParse, OutdatedIsByTheCatalogue) {
    const std::string flags = kOutdated[2];
    EXPECT_NE(std::string::npos, flags.find('R'));
    EXPECT_STREQ("-U", kOutdated.back());
}

TEST(PkgOutdated, DescribedWholeLinesOnly) {
    std::vector<Upgrade> ups{{"tailscale", "1.106.4_1", "1.106.6"}, {"git", "2.40.0", ""}};
    EXPECT_EQ(describe(ups, 200), "tailscale 1.106.4_1 \u2192 1.106.6\ngit 2.40.0");
    EXPECT_EQ(describe(ups, 33), "tailscale 1.106.4_1 \u2192 1.106.6");   // git's line doesn't fit
    EXPECT_EQ(describe(ups, 5), "");
}
