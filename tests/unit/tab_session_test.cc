// The Browser's tabs kept for later (tab_session.h): states packed and read back, a
// damaged file, and the closed tabs' limit.
#include "xserver/tab_session.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::tabsession;

TEST(TabSession, PackedAndReadBack) {
    const std::vector<std::string> states{"xweb-handoff 1\n0\n0\n0 https://a.example/\n",
                                          std::string("any\nbytes\0here", 14), "x"};
    EXPECT_EQ(unpack(pack(states)), states);
    EXPECT_EQ(readSession(sessionFile(states)), states);
    EXPECT_TRUE(readSession(sessionFile({})).empty());
}

TEST(TabSession, DamagedEndLeftOut) {
    const std::string whole = sessionFile({"first", "second"});
    // Cut inside the second: the first is still there.
    auto got = readSession(whole.substr(0, whole.size() - 3));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0], "first");
    EXPECT_TRUE(readSession("not a session\n5\nhello").empty());
    EXPECT_TRUE(unpack("abc\nxyz").empty());
    EXPECT_TRUE(unpack("99999999\nx").empty());           // (a length too long to be one)
    EXPECT_EQ(unpack(pack({"a", "b", "c"}), 2).size(), 2u);
}

TEST(TabSession, ClosedKeepsTheNewest) {
    std::deque<std::string> closed;
    for (size_t i = 0; i < kMostClosed + 5; ++i) pushClosed(closed, "tab " + std::to_string(i));
    ASSERT_EQ(closed.size(), kMostClosed);
    EXPECT_EQ(closed.back(), "tab " + std::to_string(kMostClosed + 4));
    EXPECT_EQ(closed.front(), "tab 5");
    pushClosed(closed, "");                                  // (nothing to open again)
    EXPECT_EQ(closed.size(), kMostClosed);
}
