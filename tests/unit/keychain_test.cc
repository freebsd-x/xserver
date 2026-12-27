// The keychain's file (keychain_store.h).
#include "xserver/keychain_store.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <unistd.h>

using namespace fbx::xserver;
namespace fs = std::filesystem;

namespace {

struct Keychain : ::testing::Test {
    std::string dir, at;
    void SetUp() override {
        std::string t = (fs::temp_directory_path() / "keychain-XXXXXX").string();
        ASSERT_NE(nullptr, ::mkdtemp(t.data()));
        dir = t;
        at = dir + "/keychain";
        keychain::setFile(at);
    }
    void TearDown() override { keychain::setFile(""); fs::remove_all(dir); }
    std::string text() const { std::ifstream f(at); std::stringstream s; s << f.rdbuf(); return s.str(); }
    void text(const std::string& s) const { std::ofstream(at, std::ios::trunc) << s; }
    void again() const { keychain::setFile(at); }            // as after logging in
};

TEST_F(Keychain, TheFirstPasswordIsItsOwn) {
    EXPECT_EQ(keychain::State::New, keychain::state());
    EXPECT_FALSE(keychain::unlock(""));
    EXPECT_EQ(EPERM, keychain::put("mail", "sam", "secret"));
    ASSERT_TRUE(keychain::unlock("right"));
    again();
    EXPECT_EQ(keychain::State::Locked, keychain::state()) << "with nothing in it yet, too";
    EXPECT_FALSE(keychain::unlock("wrong"));
    EXPECT_EQ(keychain::State::Locked, keychain::state());
    EXPECT_TRUE(keychain::unlock("right"));
}

TEST_F(Keychain, WhatsPutInComesOutAgain) {
    ASSERT_TRUE(keychain::unlock("right"));
    const std::string odd = "p\xC3\xA4ss\t\n\"" + std::string(500, 'x');
    ASSERT_EQ(0, keychain::put("mail", "sam", odd));
    ASSERT_EQ(0, keychain::put("mail", "alex", "2"));
    ASSERT_EQ(0, keychain::put("mail", "alex", "3"));
    EXPECT_EQ(std::string::npos, text().find("xxxx"));
    EXPECT_EQ(fs::perms::none, fs::status(at).permissions() & fs::perms(077)) << "others can read it";
    again();
    EXPECT_FALSE(keychain::get("mail", "sam"));
    EXPECT_EQ(2u, keychain::names().size());
    ASSERT_TRUE(keychain::unlock("right"));
    EXPECT_EQ(odd, keychain::get("mail", "sam"));
    EXPECT_EQ("3", keychain::get("mail", "alex"));
    EXPECT_FALSE(keychain::get("mail", "kim"));
    EXPECT_FALSE(keychain::unlock("wrong"));
    EXPECT_EQ("3", keychain::get("mail", "alex")) << "a wrong one closed it";
    keychain::lock();
    EXPECT_FALSE(keychain::get("mail", "sam"));
    EXPECT_TRUE(keychain::erase("mail", "sam"));
    EXPECT_FALSE(keychain::erase("mail", "sam"));
    ASSERT_TRUE(keychain::unlock("right"));
    EXPECT_EQ("3", keychain::get("mail", "alex"));
}

TEST_F(Keychain, ANameCantMakeALineOfItsOwn) {
    ASSERT_TRUE(keychain::unlock("right"));
    EXPECT_EQ(EINVAL, keychain::put("a\tb", "c", "d"));
    EXPECT_EQ(EINVAL, keychain::put("a", "c\nx\ty\t00\t00", "d"));
    EXPECT_EQ(EINVAL, keychain::put("#a", "c", "d"));
    EXPECT_EQ(EINVAL, keychain::put("", "c", "d"));
}

// One from before there was a check: only the password that opens what's in it.
TEST_F(Keychain, AnOlderFile) {
    ASSERT_TRUE(keychain::unlock("right"));
    ASSERT_EQ(0, keychain::put("mail", "sam", "secret"));
    ASSERT_EQ(0, keychain::put("mail", "alex", "other"));
    ASSERT_EQ(0, keychain::put("mail", "kim", "third"));
    std::string old = text();
    const size_t from = old.find("CHECK:");
    ASSERT_NE(std::string::npos, from);
    old.erase(from, old.find('\n', from) + 1 - from);
    text(old);
    again();
    EXPECT_EQ(keychain::State::Locked, keychain::state());
    EXPECT_FALSE(keychain::unlock("wrong"));
    ASSERT_TRUE(keychain::unlock("right"));
    EXPECT_EQ("secret", keychain::get("mail", "sam"));
    EXPECT_NE(std::string::npos, text().find("CHECK:"));
}

TEST_F(Keychain, ADamagedFile) {
    ASSERT_TRUE(keychain::unlock("right"));
    ASSERT_EQ(0, keychain::put("mail", "sam", "secret"));
    text(text() + "mail\todd\tzz\tnot hex\nmail\tshort\t00\t0\nrubbish\n");
    again();
    ASSERT_TRUE(keychain::unlock("right"));
    EXPECT_EQ("secret", keychain::get("mail", "sam"));
    EXPECT_FALSE(keychain::get("mail", "odd"));
    EXPECT_FALSE(keychain::get("mail", "short"));

    // Without its salt nothing opens it, and it isn't taken for a new one and written over.
    const std::string lost = "# FreeBSD-X Keychain v1\nSALT:zz\nmail\tsam\t00\t00\n";
    text(lost);
    again();
    EXPECT_EQ(keychain::State::Locked, keychain::state());
    EXPECT_FALSE(keychain::unlock("right"));
    EXPECT_FALSE(keychain::erase("mail", "sam"));
    EXPECT_EQ(lost, text());
}

}  // namespace
