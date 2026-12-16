// Whose secret opens a live desktop to a test runner.
#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#include "xserver/remote_test.h"

using namespace fbx::xserver;

namespace {
struct RemoteTest : testing::Test {
    std::filesystem::path dir;
    const std::string secret = std::string(remote_test::kTokenSize, 'a');
    void SetUp() override {
        std::string t = (std::filesystem::temp_directory_path() / "fbx-rt.XXXXXX").string();
        ASSERT_NE(::mkdtemp(t.data()), nullptr);
        dir = t;
    }
    void TearDown() override { std::filesystem::remove_all(dir); }
    std::string file(const std::string& text, mode_t mode) {
        const auto p = (dir / "token").string();
        std::ofstream(p) << text;
        ::chmod(p.c_str(), mode);
        return p;
    }
    static bool shows(const std::string& token, const std::string& s) {
        std::vector<uint8_t> payload(256);
        std::copy(s.begin(), s.end(), payload.begin());
        return remote_test::matches(token, payload);
    }
};
}  // namespace

TEST_F(RemoteTest, ReadOnceThenGone) {
    const auto p = file(secret, 0600);
    EXPECT_EQ(remote_test::takeToken(p), secret);
    EXPECT_FALSE(std::filesystem::exists(p));
    EXPECT_EQ(remote_test::takeToken(p), "");
}

TEST_F(RemoteTest, NotOneOthersCouldHaveRead) {
    EXPECT_EQ(remote_test::takeToken(file(secret, 0644)), "");
    EXPECT_EQ(remote_test::takeToken(file(secret, 0640)), "");
}

TEST_F(RemoteTest, NotTooShortNorTooLong) {
    EXPECT_EQ(remote_test::takeToken(file("", 0600)), "");
    EXPECT_EQ(remote_test::takeToken(file("short", 0600)), "");
    EXPECT_EQ(remote_test::takeToken(file(secret + "\n", 0600)), "");
}

TEST_F(RemoteTest, NotThroughALink) {
    const auto p = file(secret, 0600);
    const auto link = (dir / "link").string();
    ASSERT_EQ(::symlink(p.c_str(), link.c_str()), 0);
    EXPECT_EQ(remote_test::takeToken(link), "");
    EXPECT_EQ(remote_test::takeToken(dir.string()), "");
}

TEST_F(RemoteTest, OnlyTheSameSecretMatches) {
    EXPECT_TRUE(shows(secret, secret));
    EXPECT_FALSE(shows(secret, std::string(remote_test::kTokenSize - 1, 'a') + "b"));
    EXPECT_FALSE(shows(secret, ""));
    EXPECT_FALSE(shows("", ""));                       // no test run: nothing opens it
    EXPECT_FALSE(remote_test::matches(secret, {}));
}
