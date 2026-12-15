// FreeBSD-X's own update: reading what the updater left, and knowing a running
// program whose file was replaced by it.
#include "xserver/desktop_update.h"
#include "xserver/peer_identity.h"
#include <gtest/gtest.h>

using namespace fbx::xserver;
using S = fbx::shared::DesktopUpdate;

TEST(DesktopUpdate, ReadsTheStatus) {
    const auto s = desktopupdate::parse("state=available\npid=42\nwhen=1000\ninstalled=1.0.0.202612152312\n"
                                        "available=1.0.0.202612170001\nnote=\n", 500);
    EXPECT_EQ(s.state.state_, S::Available);
    EXPECT_EQ(s.pid, 42);
    EXPECT_EQ(s.state.when_, 1000);
    EXPECT_STREQ(s.state.installed_, "1.0.0.202612152312");
    EXPECT_STREQ(s.state.available_, "1.0.0.202612170001");
}

TEST(DesktopUpdate, NothingOrNonsenseIsUnknown) {
    for (const char* text : {"", "state", "state=\n", "state=what\n", "=\n=\n"})
        EXPECT_EQ(desktopupdate::parse(text, 0).state.state_, S::Unknown) << text;
    const auto s = desktopupdate::parse("state=failed\nnote=" + std::string(500, 'x'), 0);
    EXPECT_EQ(std::strlen(s.state.note_), sizeof(s.state.note_) - 1);
}

TEST(DesktopUpdate, RestartOnlyWhileTheOldOneRuns) {
    EXPECT_EQ(desktopupdate::parse("state=installed\nwhen=1000\n", 900).state.state_, S::Restart);
    EXPECT_EQ(desktopupdate::parse("state=installed\nwhen=1000\n", 1001).state.state_, S::UpToDate);
}

TEST(PeerIdentity, AProgramIsKnownAfterItsFileIsReplaced) {
    peer::Seen seen;
    const timeval t{100, 5}, later{100, 6};
    EXPECT_EQ(seen.remember(7, t, ""), "");                       // never seen while it had a path
    EXPECT_EQ(seen.remember(7, t, "/usr/local/bin/freebsdx"), "/usr/local/bin/freebsdx");
    EXPECT_EQ(seen.remember(7, t, ""), "/usr/local/bin/freebsdx");
    EXPECT_EQ(seen.remember(7, later, ""), "");                   // another process, same pid
    EXPECT_EQ(seen.remember(8, t, ""), "");
    EXPECT_EQ(seen.remember(7, t, "/tmp/other"), "/tmp/other");   // it became another program
    EXPECT_EQ(seen.remember(7, t, ""), "/tmp/other");
}
