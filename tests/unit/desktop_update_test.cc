// FreeBSD-X's own update: reading what the updater left, and knowing a running
// program whose file was replaced by it.
#include "xserver/desktop_update.h"
#include "xserver/peer_identity.h"

#include <filesystem>
#include <fstream>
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

TEST(DesktopUpdate, LooksOnceADay) {
    const int64_t now = 1'800'000'000, hour = 3600;
    const auto last = [](const char* text) { return desktopupdate::parse(text, 0).state; };
    const auto none = last(""), current = last("state=current\n");
    EXPECT_TRUE(desktopupdate::lookDue(now, 0, none));                       // never
    EXPECT_FALSE(desktopupdate::lookDue(now, now - hour, current));
    EXPECT_FALSE(desktopupdate::lookDue(now, now - 20 * hour, none));        // (the computer was restarted since)
    EXPECT_TRUE(desktopupdate::lookDue(now, now - 24 * hour, current));
    EXPECT_TRUE(desktopupdate::lookDue(now, now + 40 * hour, current));      // the clock was wrong
    EXPECT_FALSE(desktopupdate::lookDue(now, now - 48 * hour, last("state=installing\n")));
    const auto offline = last("state=failed\nnote=The list of updates couldn't be fetched: no address\n");
    EXPECT_FALSE(desktopupdate::lookDue(now, now - 600, offline));
    EXPECT_TRUE(desktopupdate::lookDue(now, now - hour, offline));           // tried again
    const auto nowhere = last("state=failed\nnote=No signed update source is set up yet.\n");
    EXPECT_FALSE(desktopupdate::lookDue(now, now - 2 * hour, nowhere));
    EXPECT_TRUE(desktopupdate::lookDue(now, now - 25 * hour, nowhere));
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

// Who sent a request is asked all the time: the disk is only looked at once for it.
TEST(RealPaths, LookedUpOnce) {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    char t[] = "/tmp/fbxpathsXXXXXX";
    const std::string d = fs::canonical(::mkdtemp(t)).string() + "/";
    fbx::xserver::peer::RealPaths p;
    const auto now = std::chrono::steady_clock::now();
    std::ofstream(d + "files") << "x";
    fs::create_symlink(d + "files", d + "alias");
    for (int i = 0; i < 50; ++i) {
        EXPECT_TRUE(p.leadsTo(d + "files", d + "files", now));
        EXPECT_TRUE(p.leadsTo(d + "alias", d + "files", now));
        EXPECT_FALSE(p.leadsTo(d + "files", d + "settings", now));
        EXPECT_FALSE(p.leadsTo(d + "settings", d + "files", now));      // (not there)
    }
    EXPECT_EQ(p.looked_up, 3u);
    // One that's installed later is known at once, and never taken for another.
    EXPECT_FALSE(p.leadsTo(d + "settings", d + "settings", now));
    std::ofstream(d + "settings") << "x";
    EXPECT_TRUE(p.leadsTo(d + "settings", d + "settings", now));
    EXPECT_FALSE(p.leadsTo(d + "settings", d + "files", now));
    // A link that's made later: within the minute.
    EXPECT_FALSE(p.leadsTo(d + "later", d + "files", now));
    fs::create_symlink(d + "files", d + "later");
    EXPECT_TRUE(p.leadsTo(d + "later", d + "files", now + 61s));
    fs::remove_all(d);
}
