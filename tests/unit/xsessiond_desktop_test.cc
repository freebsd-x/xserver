// DesktopController (xsessiond's desktop launcher) against recording ops:
// sign-in screen → the person's desktop → back, the hand-over, giving up on a
// desktop that keeps ending, and the environment a desktop starts with.
// The daemon end to end (real processes, headless) is the e2e `own-desktop`.

#include "xserver/xsessiond_desktop.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace fbx::xserver::xsessiond;

namespace {

class RecordingOps : public DesktopOps {
public:
    std::vector<std::string> calls;
    pid_t next = 100;
    bool fail_greeter = false, fail_desktop = false;

    pid_t startGreeter() override { calls.push_back("greeter"); return fail_greeter ? -1 : next++; }
    pid_t startDesktop(const std::string& u) override { calls.push_back("desktop " + u); return fail_desktop ? -1 : next++; }
    void endDesktop(const std::string& u) override { calls.push_back("end " + u); }
    void endGroup(pid_t p) override { calls.push_back("group " + std::to_string(p)); }
    void gaveUp(const std::string& why) override { calls.push_back("gave up: " + why); }
};

using S = DesktopController::State;

TEST(XsessiondDesktop, SignInThenOutGoesBackToTheSignInScreen) {
    RecordingOps ops;
    DesktopController d(ops);
    d.start(0);
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(d.pid(), 100);
    EXPECT_TRUE(d.launch("sam", 1000));
    EXPECT_EQ(d.state(), S::HandingOver);
    EXPECT_FALSE(d.launch("alex", 1100));              // once
    EXPECT_TRUE(d.exited(100, false, 1200));           // the greeter ends
    EXPECT_EQ(d.state(), S::Desktop);
    EXPECT_EQ(d.user(), "sam");
    EXPECT_EQ(d.pid(), 101);
    EXPECT_TRUE(d.exited(101, false, 60'000));         // signed out
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(d.user(), "");
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"greeter", "group 100", "desktop sam", "group 101", "end sam", "greeter"}));
}

// A live USB stick (xsessiond_autologin): the desktop first, no sign-in screen.
TEST(XsessiondDesktop, SignedInAtStart) {
    RecordingOps ops;
    DesktopController d(ops);
    d.startSignedIn("live", 0);
    EXPECT_EQ(d.state(), S::Desktop);
    EXPECT_EQ(d.user(), "live");
    EXPECT_EQ(d.pid(), 100);
    d.startSignedIn("sam", 10);                        // once
    EXPECT_EQ(d.user(), "live");
    EXPECT_TRUE(d.exited(100, false, 60'000));         // signed out: asked from now on
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"desktop live", "group 100", "end live", "greeter"}));
}

TEST(XsessiondDesktop, SignedInAtStartButTheDesktopCantStart) {
    RecordingOps ops;
    ops.fail_desktop = true;
    DesktopController d(ops);
    d.startSignedIn("live", 0);
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"desktop live", "end live", "greeter"}));
}

TEST(XsessiondDesktop, NotOursIsIgnored) {
    RecordingOps ops;
    DesktopController d(ops);
    d.start(0);
    EXPECT_FALSE(d.exited(555, true, 10));
    EXPECT_FALSE(d.exited(-1, true, 10));
    EXPECT_EQ(d.state(), S::Greeter);
}

TEST(XsessiondDesktop, LaunchOnlyFromTheSignInScreen) {
    RecordingOps ops;
    DesktopController d(ops);
    EXPECT_FALSE(d.launch("sam", 0));                  // not started
    d.start(0);
    EXPECT_FALSE(d.launch("", 0));
    d.launch("sam", 0);
    d.exited(100, false, 10);
    EXPECT_FALSE(d.launch("alex", 20));                // a desktop is up
}

TEST(XsessiondDesktop, AGreeterThatDoesNotEndIsEnded) {
    RecordingOps ops;
    DesktopController d(ops);
    d.start(0);
    d.launch("sam", 1000);
    EXPECT_EQ(d.due(), 1000 + DesktopController::kHandOverMs);
    d.tick(2000);
    EXPECT_EQ(ops.calls.size(), 1u);
    d.tick(1000 + DesktopController::kHandOverMs);
    EXPECT_EQ(ops.calls.back(), "group 100");
    EXPECT_EQ(d.due(), -1);                            // once
    d.exited(100, true, 7000);                         // (ended by it: still hands over)
    EXPECT_EQ(d.state(), S::Desktop);
}

TEST(XsessiondDesktop, ADesktopThatKeepsCrashingIsGivenUp) {
    RecordingOps ops;
    DesktopController d(ops);
    int64_t t = 0;
    d.start(t);
    for (int i = 0; i < DesktopController::kMaxQuickExits; ++i) {
        ASSERT_EQ(d.state(), S::Greeter) << i;
        d.launch("sam", t += 100);
        d.exited(d.pid(), false, t += 100);           // greeter hands over
        d.exited(d.pid(), true, t += 100);            // the desktop crashes at once
    }
    EXPECT_EQ(d.state(), S::GaveUp);
    EXPECT_EQ(ops.calls.back(), "gave up: the desktop of sam ended 5 times, each soon after it started");
    d.launch("sam", t);
    EXPECT_EQ(d.state(), S::GaveUp);
}

TEST(XsessiondDesktop, AQuickCleanSignOutIsNotACrash) {
    RecordingOps ops;
    DesktopController d(ops);
    int64_t t = 0;
    d.start(t);
    for (int i = 0; i < 10; ++i) {
        d.launch("sam", t += 100);
        d.exited(d.pid(), false, t += 100);
        d.exited(d.pid(), false, t += 100);           // signed out at once, cleanly
    }
    EXPECT_EQ(d.state(), S::Greeter);
}

TEST(XsessiondDesktop, AGreeterThatKeepsEndingIsGivenUp) {
    RecordingOps ops;
    DesktopController d(ops);
    int64_t t = 0;
    d.start(t);
    for (int i = 0; i < 4; ++i) d.exited(d.pid(), false, t += 100);
    EXPECT_EQ(d.state(), S::Greeter);
    d.exited(d.pid(), false, t += 20'000);            // (a long one: the count starts again)
    for (int i = 0; i < 4; ++i) d.exited(d.pid(), false, t += 100);
    EXPECT_EQ(d.state(), S::Greeter);
    d.exited(d.pid(), false, t += 100);
    EXPECT_EQ(d.state(), S::GaveUp);
}

TEST(XsessiondDesktop, NoGreeterProgramGivesUp) {
    RecordingOps ops;
    ops.fail_greeter = true;
    DesktopController d(ops);
    d.start(0);
    EXPECT_EQ(d.state(), S::GaveUp);
    EXPECT_EQ(ops.calls.back(), "gave up: the sign-in screen couldn't be started");
}

TEST(XsessiondDesktop, ADesktopThatCantStartClosesTheSessionAndSignsInAgain) {
    RecordingOps ops;
    ops.fail_desktop = true;
    DesktopController d(ops);
    d.start(0);
    d.launch("sam", 10);
    d.exited(100, false, 20);
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"greeter", "group 100", "desktop sam", "end sam", "greeter"}));
}

TEST(XsessiondDesktop, StopEndsTheDesktopAndItsSession) {
    RecordingOps ops;
    DesktopController d(ops);
    d.start(0);
    d.launch("sam", 10);
    d.exited(100, false, 20);
    d.stop();
    EXPECT_EQ(d.state(), S::Off);
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"greeter", "group 100", "desktop sam", "group 101", "end sam"}));
    RecordingOps ops2;
    DesktopController g(ops2);
    g.start(0);
    g.stop();
    EXPECT_EQ(ops2.calls, (std::vector<std::string>{"greeter", "group 100"}));   // (no session to end)
}

TEST(XsessiondDesktop, TheEnvironmentIsTheirsOnly) {
    const auto env = desktopEnvironment("sam", "/home/sam", "", "/var/run/xdg/sam",
                                        {"HOME=/elsewhere", "TZ=Asia/Seoul", "bad", "=x"});
    EXPECT_EQ(env, (std::vector<std::string>{"USER=sam", "LOGNAME=sam", "HOME=/home/sam", "SHELL=/usr/sbin/nologin",
                                             "XDG_RUNTIME_DIR=/var/run/xdg/sam",
                                             "XBUS_SOCKET=/var/run/xdg/sam/freebsdx.sock", "TZ=Asia/Seoul"}));
}

TEST(XsessiondDesktop, RuntimeDirOnlyForPlainNames) {
    EXPECT_EQ(runtimeDir("/var/run/xdg", "sam"), "/var/run/xdg/sam");
    EXPECT_EQ(runtimeDir("/var/run/xdg", "a.b-c_1"), "/var/run/xdg/a.b-c_1");
    EXPECT_EQ(runtimeDir("/var/run/xdg", ""), "");
    EXPECT_EQ(runtimeDir("/var/run/xdg", ".."), "");
    EXPECT_EQ(runtimeDir("/var/run/xdg", "a/b"), "");
    EXPECT_EQ(runtimeDir("/var/run/xdg", std::string(33, 'a')), "");
}

} // namespace

// Switching user (design §17 step 5): desktops behind, the sign-in screen in front.
namespace {
class SwitchingOps : public RecordingOps {
public:
    bool behind_ok = true;
    bool toBehind(const std::string& u, pid_t) override { calls.push_back("behind " + u); return behind_ok; }
};

// sam signed in and in front; the greeter was pid 100, sam's desktop 101.
void samInFront(DesktopController& d) {
    d.start(0);
    ASSERT_TRUE(d.launch("sam", 1000));
    ASSERT_TRUE(d.exited(100, false, 1200));
    ASSERT_EQ(d.state(), S::Desktop);
}
}  // namespace

TEST(XsessiondDesktopSwitching, SomeoneElseSignsInWhileTheFirstStays) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    EXPECT_TRUE(d.showSignIn("sam", 2000));
    EXPECT_EQ(d.state(), S::WaitingForSeat);
    EXPECT_EQ(d.user(), "");
    d.seatFree(2100);                            // sam's gone behind
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(d.pid(), 102);
    EXPECT_TRUE(d.launch("alex", 3000));
    EXPECT_TRUE(d.exited(102, false, 3100));
    EXPECT_EQ(d.state(), S::Desktop);
    EXPECT_EQ(d.user(), "alex");
    EXPECT_EQ(d.users(), (std::vector<std::string>{"sam", "alex"}));
    EXPECT_EQ(d.pidOf("sam"), 101);
    EXPECT_EQ(d.pidOf("alex"), 103);
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"greeter", "group 100", "desktop sam", "behind sam",
                                                   "greeter", "group 102", "desktop alex"}));
}

TEST(XsessiondDesktopSwitching, BackToTheOneBehind) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    EXPECT_FALSE(d.launch("sam", 3000));         // sam has one: SwitchTo, not a second
    EXPECT_TRUE(d.switchTo("sam", 3000));
    EXPECT_EQ(d.state(), S::HandingOver);
    EXPECT_TRUE(d.exited(102, false, 3100));     // the sign-in screen ends
    EXPECT_EQ(d.state(), S::Desktop);
    EXPECT_EQ(d.user(), "sam");
    EXPECT_EQ(d.frontDue(), "sam");              // the daemon brings it in front
    EXPECT_EQ(d.pid(), 101);
    d.frontDone(true, 3200);
    EXPECT_EQ(d.frontDue(), "");
    EXPECT_EQ(d.users(), std::vector<std::string>{"sam"});
}

TEST(XsessiondDesktopSwitching, SwitchToOnlySomeoneSignedIn) {
    SwitchingOps ops;
    DesktopController d(ops);
    d.start(0);
    EXPECT_FALSE(d.switchTo("sam", 10));
    EXPECT_EQ(d.state(), S::Greeter);
}

TEST(XsessiondDesktopSwitching, TheOneBehindEndsBeforeItIsPicked) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    ASSERT_TRUE(d.switchTo("sam", 3000));
    EXPECT_TRUE(d.exited(101, true, 3050));      // sam's desktop crashed, behind
    EXPECT_EQ(d.state(), S::HandingOver);        // (nothing on screen changes)
    EXPECT_TRUE(d.exited(102, false, 3100));
    EXPECT_EQ(d.state(), S::Greeter);            // nothing to bring: signing in again
    EXPECT_EQ(d.frontDue(), "");
}

TEST(XsessiondDesktopSwitching, ItCouldNotBeBroughtBack) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    ASSERT_TRUE(d.switchTo("sam", 3000));
    ASSERT_TRUE(d.exited(102, false, 3100));
    d.frontDone(false, 3200);
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(d.user(), "");
}

TEST(XsessiondDesktopSwitching, OnlyTheOneInFrontSwitches) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    EXPECT_FALSE(d.showSignIn("alex", 2000));    // not alex's
    EXPECT_FALSE(d.showSignIn("", 2000));
    ops.behind_ok = false;
    EXPECT_FALSE(d.showSignIn("sam", 2000));     // the seat wouldn't
    EXPECT_EQ(d.state(), S::Desktop);
    EXPECT_EQ(d.user(), "sam");
}

TEST(XsessiondDesktopSwitching, TheLimit) {
    SwitchingOps ops;
    DesktopController d(ops);
    d.setMaxDesktops(2);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    ASSERT_TRUE(d.launch("alex", 3000));
    ASSERT_TRUE(d.exited(102, false, 3100));
    ASSERT_TRUE(d.showSignIn("alex", 4000));
    d.seatFree(4100);
    EXPECT_TRUE(d.full());
    EXPECT_FALSE(d.launch("kim", 5000));         // two already
    EXPECT_TRUE(d.switchTo("sam", 5000));        // but back to one is fine
}

TEST(XsessiondDesktopSwitching, SigningOutInFrontLeavesTheOthers) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    ASSERT_TRUE(d.launch("alex", 3000));
    ASSERT_TRUE(d.exited(102, false, 3100));
    ops.calls.clear();
    EXPECT_TRUE(d.exited(103, false, 60'000));   // alex signs out
    EXPECT_EQ(d.state(), S::Greeter);
    EXPECT_EQ(d.users(), std::vector<std::string>{"sam"});
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"group 103", "end alex", "greeter"}));
}

TEST(XsessiondDesktopSwitching, StopEndsEveryone) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    ASSERT_TRUE(d.launch("alex", 3000));
    ASSERT_TRUE(d.exited(102, false, 3100));
    ops.calls.clear();
    d.stop();
    EXPECT_EQ(ops.calls, (std::vector<std::string>{"group 101", "end sam", "group 103", "end alex"}));
    EXPECT_EQ(d.users(), std::vector<std::string>{});
    EXPECT_EQ(d.state(), S::Off);
}

TEST(XsessiondDesktopSwitching, PidsIncludeEveryone) {
    SwitchingOps ops;
    DesktopController d(ops);
    samInFront(d);
    ASSERT_TRUE(d.showSignIn("sam", 2000));
    d.seatFree(2100);
    EXPECT_EQ(d.pids(), (std::vector<pid_t>{102, 101}));
}
