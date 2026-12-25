// Pure XKB layout/variant validation.

#include "xserver/keymap.h"
#include "xserver/computer_defaults.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::keymap;

TEST(Keymap, ValidLayouts) {
    EXPECT_TRUE(isValidLayout("us"));
    EXPECT_TRUE(isValidLayout("fr"));
    EXPECT_TRUE(isValidLayout("latam"));
}

TEST(Keymap, RejectsBadLayouts) {
    EXPECT_FALSE(isValidLayout(""));                 // empty
    EXPECT_FALSE(isValidLayout("US"));               // uppercase
    EXPECT_FALSE(isValidLayout("us2"));              // digit
    EXPECT_FALSE(isValidLayout("us;rm -rf"));        // injection chars
    EXPECT_FALSE(isValidLayout("abcdefghijklmnop"));  // 16 > 15
}

TEST(Keymap, Variants) {
    EXPECT_TRUE(isValidVariant(""));                 // no variant is valid
    EXPECT_TRUE(isValidVariant("dvorak"));
    EXPECT_TRUE(isValidVariant("nodeadkeys"));
    EXPECT_FALSE(isValidVariant("Dvorak"));          // uppercase
    EXPECT_FALSE(isValidVariant("intl3"));           // digit
}

// The installer's first-start file: what it can't mean is as if it weren't said.
TEST(Keymap, AsTheComputerWasSetUp) {
    using fbx::xserver::readComputerDefaults;
    auto d = readComputerDefaults("locale=ko_KR.UTF-8\nkeyboard=us:dvorak\n");
    EXPECT_EQ(d.locale, "ko_KR.UTF-8"); EXPECT_EQ(d.layout, "us"); EXPECT_EQ(d.variant, "dvorak");
    d = readComputerDefaults("keyboard=de");
    EXPECT_EQ(d.locale, ""); EXPECT_EQ(d.layout, "de"); EXPECT_EQ(d.variant, "");
    for (const char* no : {"", "keyboard=", "keyboard=US", "keyboard=us;x", "keyboard=us:b c", "Keyboard=de", "nonsense"})
        EXPECT_EQ(readComputerDefaults(no).layout, "") << no;
}
