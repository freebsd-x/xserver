// SeatController (xsessiond's native seat) against a recording SeatOps: the VT
// switch handshake, the ack timeout, ownership, and giving the console back.
// The daemon end-to-end (real signals, real socket) is in xsessiond_smoke_test.

#include "xserver/console_screen.h"
#include "xserver/lid_state.h"
#include "xserver/xsessiond_seat.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace fbx::xserver;
using namespace fbx::xserver::xsessiond;

namespace {

class RecordingOps : public SeatOps {
public:
    std::vector<std::string> calls;
    bool take_ok = true;
    bool push_ok = true;

    bool takeVt(int fd) override { calls.push_back("take " + std::to_string(fd)); return take_ok; }
    void restoreVt() override { calls.push_back("restore"); }
    void allowRelease() override { calls.push_back("release"); }
    void ackAcquire() override { calls.push_back("acquire"); }
    int activateVt(int n) override { calls.push_back("activate " + std::to_string(n)); return 0; }
    void quiesceDevices(int fd) override { calls.push_back("quiesce " + std::to_string(fd)); }
    void resumeDevices(int fd) override { calls.push_back("resume " + std::to_string(fd)); }
    bool push(int fd, Reply which) override {
        calls.push_back(std::string(which == Reply::SeatDisable ? "disable " : "enable ") +
                        std::to_string(fd));
        return push_ok;
    }
};

using V = std::vector<std::string>;

TEST(XsessiondSeat, TakeClaimsTheVtOnce) {
    RecordingOps ops;
    SeatController seat(ops);
    EXPECT_EQ(seat.take(7), 1);
    EXPECT_EQ(seat.take(7), 1);           // the owner again: no second claim
    EXPECT_EQ(seat.take(8), -EBUSY);
    EXPECT_EQ(ops.calls, V{"take 7"});
    EXPECT_EQ(seat.owner(), 7);
    EXPECT_EQ(seat.state(), SeatController::State::Active);
}

TEST(XsessiondSeat, FailedTakeLeavesNoOwner) {
    RecordingOps ops;
    ops.take_ok = false;
    SeatController seat(ops);
    EXPECT_EQ(seat.take(7), -EIO);
    EXPECT_EQ(seat.owner(), -1);
    EXPECT_EQ(seat.deviceAccess(7), 0);   // plain broker rules still apply
}

TEST(XsessiondSeat, SwitchAwayWaitsForTheAck) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    ops.calls.clear();

    seat.onReleaseRequest(1000);
    EXPECT_EQ(ops.calls, V{"disable 7"});              // nothing let go yet
    EXPECT_EQ(seat.state(), SeatController::State::Releasing);
    EXPECT_EQ(seat.pollTimeoutMs(1500), 1500);

    seat.onDisableAck(8);                              // not the owner: ignored
    EXPECT_EQ(seat.state(), SeatController::State::Releasing);

    seat.onDisableAck(7);
    EXPECT_EQ(ops.calls, (V{"disable 7", "quiesce 7", "release"}));
    EXPECT_EQ(seat.state(), SeatController::State::Inactive);
    EXPECT_EQ(seat.pollTimeoutMs(1500), -1);
}

TEST(XsessiondSeat, UnansweredReleaseGoesAheadAtTheDeadline) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    ops.calls.clear();

    seat.onReleaseRequest(1000);
    seat.onTick(1000 + SeatController::kAckTimeoutMs - 1);
    EXPECT_EQ(seat.state(), SeatController::State::Releasing);
    EXPECT_EQ(seat.pollTimeoutMs(1000 + SeatController::kAckTimeoutMs - 1), 1);
    seat.onTick(1000 + SeatController::kAckTimeoutMs);
    EXPECT_EQ(ops.calls, (V{"disable 7", "quiesce 7", "release"}));
    EXPECT_EQ(seat.state(), SeatController::State::Inactive);

    seat.onDisableAck(7);                              // late ack: nothing more
    EXPECT_EQ(ops.calls.size(), 3u);
}

TEST(XsessiondSeat, ReleaseWithNobodyToTellIsImmediate) {
    RecordingOps ops;
    ops.push_ok = false;
    SeatController seat(ops);
    seat.take(7);
    ops.calls.clear();
    seat.onReleaseRequest(0);
    EXPECT_EQ(ops.calls, (V{"disable 7", "quiesce 7", "release"}));
}

TEST(XsessiondSeat, SwitchBackResumesThenTellsTheOwner) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.onReleaseRequest(0);
    seat.onDisableAck(7);
    ops.calls.clear();

    seat.onAcquire();
    EXPECT_EQ(ops.calls, (V{"acquire", "resume 7", "enable 7"}));
    EXPECT_EQ(seat.state(), SeatController::State::Active);
}

TEST(XsessiondSeat, AcquireWhileActiveIsOnlyAcknowledged) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    ops.calls.clear();
    seat.onAcquire();
    EXPECT_EQ(ops.calls, V{"acquire"});
}

TEST(XsessiondSeat, NoOwnerIgnoresKernelRequests) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.onReleaseRequest(0);
    seat.onAcquire();
    seat.onTick(99999);
    EXPECT_TRUE(ops.calls.empty());
}

TEST(XsessiondSeat, DeviceAccessFollowsOwnerAndState) {
    RecordingOps ops;
    SeatController seat(ops);
    EXPECT_EQ(seat.deviceAccess(7), 0);
    seat.take(7);
    EXPECT_EQ(seat.deviceAccess(7), 0);
    EXPECT_EQ(seat.deviceAccess(8), -EBUSY);
    seat.onReleaseRequest(0);
    EXPECT_EQ(seat.deviceAccess(7), -EAGAIN);         // waiting for the ack
    seat.onDisableAck(7);
    EXPECT_EQ(seat.deviceAccess(7), -EAGAIN);         // switched away
    seat.onAcquire();
    EXPECT_EQ(seat.deviceAccess(7), 0);
}

TEST(XsessiondSeat, SwitchVtOnlyByTheOwnerAndInRange) {
    RecordingOps ops;
    SeatController seat(ops);
    EXPECT_EQ(seat.switchTo(7, 2), -EPERM);           // nobody owns it
    seat.take(7);
    EXPECT_EQ(seat.switchTo(8, 2), -EPERM);
    EXPECT_EQ(seat.switchTo(7, 0), -EINVAL);
    EXPECT_EQ(seat.switchTo(7, 65), -EINVAL);
    EXPECT_EQ(seat.switchTo(7, 2), 0);
    EXPECT_EQ(ops.calls, (V{"take 7", "activate 2"}));
}

TEST(XsessiondSeat, OwnerDisconnectRestoresTheConsole) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.onDisconnect(8);                              // someone else: nothing
    EXPECT_EQ(ops.calls, V{"take 7"});
    seat.onDisconnect(7);
    EXPECT_EQ(ops.calls, (V{"take 7", "restore"}));
    EXPECT_EQ(seat.owner(), -1);
    EXPECT_EQ(seat.state(), SeatController::State::Idle);
    EXPECT_EQ(seat.take(8), 1);                        // free for the next one
}

TEST(XsessiondSeat, CrashMidSwitchStillLetsTheSwitchHappen) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.onReleaseRequest(0);
    ops.calls.clear();
    seat.onDisconnect(7);                              // died before acking
    EXPECT_EQ(ops.calls, (V{"release", "restore"}));
    EXPECT_EQ(seat.pollTimeoutMs(0), -1);
}

TEST(XsessiondSeat, ShutdownGivesTheConsoleBack) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.shutdown();                                   // nothing owned: nothing to do
    EXPECT_TRUE(ops.calls.empty());
    seat.take(7);
    seat.onReleaseRequest(0);                          // mid-switch, even
    ops.calls.clear();
    seat.shutdown();
    EXPECT_EQ(ops.calls, (V{"release", "restore"}));
    EXPECT_EQ(seat.owner(), -1);
}

TEST(XsessiondSeat, VtFromTtyName) {
    EXPECT_EQ(vtFromTtyName("ttyv0"), 1);
    EXPECT_EQ(vtFromTtyName("ttyv1"), 2);
    EXPECT_EQ(vtFromTtyName("ttyv9"), 10);
    EXPECT_EQ(vtFromTtyName("ttyva"), 11);
    EXPECT_EQ(vtFromTtyName("ttyvb"), 12);
    EXPECT_EQ(vtFromTtyName("/dev/ttyv2"), 3);
    EXPECT_EQ(vtFromTtyName("ttyv"), 0);
    EXPECT_EQ(vtFromTtyName("ttyvz"), 0);
    EXPECT_EQ(vtFromTtyName("ttyvA"), 0);
    EXPECT_EQ(vtFromTtyName("pts/3"), 0);
    EXPECT_EQ(vtFromTtyName("console"), 0);
    EXPECT_EQ(vtFromTtyName(""), 0);
}

TEST(XsessiondSeat, DisconnectWhileSwitchedAway) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.onReleaseRequest(0);
    seat.onDisableAck(7);
    ops.calls.clear();
    seat.onDisconnect(7);
    EXPECT_EQ(ops.calls, V{"restore"});
    seat.onAcquire();                                  // no owner now: ignored
    EXPECT_EQ(ops.calls, V{"restore"});
}

TEST(XsessiondSeat, HeldForTheNextOneNoConsoleBetween) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    EXPECT_EQ(seat.hold(8, 1000), -EPERM);             // not the owner
    EXPECT_FALSE(seat.holding(7));
    EXPECT_EQ(seat.hold(7, 1000), 1);
    EXPECT_TRUE(seat.holding(7));
    ops.calls.clear();
    seat.onDisconnect(7);
    EXPECT_EQ(seat.state(), SeatController::State::Held);
    EXPECT_EQ(seat.owner(), -1);
    EXPECT_EQ(seat.pollTimeoutMs(2000), 9000);
    EXPECT_EQ(seat.take(9), 1);
    EXPECT_TRUE(ops.calls.empty());                    // the VT never let go, nor claimed again
    EXPECT_EQ(seat.pollTimeoutMs(2000), -1);
    seat.onTick(60'000);
    seat.onDisconnect(9);                              // that one crashed: the console
    EXPECT_EQ(ops.calls, V{"restore"});
}

TEST(XsessiondSeat, HeldAndNobodyComes) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.hold(7, 1000);
    ops.calls.clear();
    seat.onDisconnect(7);
    seat.onTick(10'999);
    EXPECT_TRUE(ops.calls.empty());
    seat.onTick(11'000);
    EXPECT_EQ(ops.calls, V{"restore"});
    EXPECT_EQ(seat.state(), SeatController::State::Idle);
    EXPECT_EQ(seat.take(8), 1);
    EXPECT_EQ(ops.calls, (V{"restore", "take 8"}));
}

TEST(XsessiondSeat, HeldThenSwitchedAwayOrStopped) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.hold(7, 0);
    seat.onDisconnect(7);
    ops.calls.clear();
    seat.onReleaseRequest(100);
    EXPECT_EQ(ops.calls, (V{"release", "restore"}));
    seat.take(8);
    seat.hold(8, 0);
    seat.onDisconnect(8);
    ops.calls.clear();
    seat.shutdown();
    EXPECT_EQ(ops.calls, V{"restore"});
}

TEST(XsessiondSeat, HoldAskedForAndNeverEnded) {
    RecordingOps ops;
    SeatController seat(ops);
    seat.take(7);
    seat.hold(7, 0);
    seat.onTick(10'000);
    EXPECT_FALSE(seat.holding(7));
    EXPECT_EQ(seat.state(), SeatController::State::Active);
    ops.calls.clear();
    seat.onDisconnect(7);
    EXPECT_EQ(ops.calls, V{"restore"});
    seat.take(8);                                      // not while it's switched away
    seat.onReleaseRequest(0);
    EXPECT_EQ(seat.hold(8, 0), -EAGAIN);
}

TEST(ConsoleScreens, ThereAndBack) {
    ConsoleScreen on{21, 23, 97, 0, 4, true, {}};
    for (size_t i = 0; i < on.mode.size(); ++i) on.mode[i] = static_cast<uint8_t>(i * 7);
    const std::vector<ConsoleScreen> all{on, ConsoleScreen{40, 41, 0, 0, 0, false, {}}};
    const std::string t = formatConsoleScreens(all);
    ASSERT_TRUE(parseConsoleScreens(t));
    EXPECT_EQ(*parseConsoleScreens(t), all);
    EXPECT_TRUE(parseConsoleScreens("")->empty());
    for (const char* bad : {"21.23.97.0.0.", "0.1.1.0.0.;", "21.23.97.0.;", "21.23.97.0.0.zz;", "a.1.1.0.0.;", "21.23.-1.0.0.;", ";"})
        EXPECT_FALSE(parseConsoleScreens(bad)) << bad;
    std::string hexed = t;
    hexed[t.find(';') - 1] = 'g';
    EXPECT_FALSE(parseConsoleScreens(hexed));
}

TEST(LidState, AskedOfTheKernel) {
    EXPECT_FALSE(lid::closed("dev.no_such_lid.0.state"));   // no lid: nothing to say
    EXPECT_EQ(lid::closed("kern.osreldate"), false);        // (not 0: open)
}

} // namespace

// Switching user: desktops behind on the one VT (design §17 step 5).
using St = SeatController::State;

TEST(XsessiondSeat, SentBehindKeepsTheVtForTheNext) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    EXPECT_EQ(seat.sendBehind(7, 1000), 1);
    EXPECT_EQ(seat.state(), St::Releasing);
    EXPECT_EQ(seat.take(9), -EBUSY);           // (not before it's gone behind)
    seat.onDisableAck(7);
    EXPECT_TRUE(seat.isBehind(7));
    EXPECT_TRUE(seat.vacant());
    EXPECT_EQ(seat.deviceAccess(7), -EAGAIN);  // behind: no devices
    EXPECT_EQ(seat.take(7), -EBUSY);           // ... nor the seat, but by bringFront
    EXPECT_EQ(seat.take(9), 1);                // the sign-in screen: no new VT claim
    EXPECT_EQ(seat.owner(), 9);
    EXPECT_EQ(ops.calls, (V{"take 7", "disable 7", "quiesce 7"}));   // never "release": no VT switch
}

TEST(XsessiondSeat, BroughtBackInFront) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisableAck(7);
    ASSERT_EQ(seat.take(9), 1);                // the sign-in screen
    ASSERT_EQ(seat.hold(9, 100), 1);           // it ends for 7 to come back
    EXPECT_EQ(seat.bringFront(7, 200), -EBUSY);   // (not while 9 is still there)
    seat.onDisconnect(9);
    ASSERT_TRUE(seat.vacant());
    ops.calls.clear();
    EXPECT_EQ(seat.bringFront(7, 300), 1);
    EXPECT_EQ(seat.owner(), 7);
    EXPECT_EQ(seat.state(), St::Active);
    EXPECT_FALSE(seat.isBehind(7));
    EXPECT_EQ(seat.deviceAccess(7), 0);
    EXPECT_EQ(ops.calls, (V{"resume 7", "enable 7"}));
    EXPECT_EQ(seat.bringFront(7, 400), -ESRCH);   // (not behind any more)
}

TEST(XsessiondSeat, BehindWithNoAckGoesAnyway) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 1000), 1);
    seat.onTick(1000 + SeatController::kAckTimeoutMs);
    EXPECT_TRUE(seat.isBehind(7));
    EXPECT_TRUE(seat.vacant());
}

TEST(XsessiondSeat, OnlyTheOneInFrontGoesBehind) {
    RecordingOps ops;
    SeatController seat(ops);
    EXPECT_EQ(seat.sendBehind(7, 0), -EPERM);   // nobody's
    ASSERT_EQ(seat.take(7), 1);
    EXPECT_EQ(seat.sendBehind(8, 0), -EPERM);
    seat.onReleaseRequest(0);                   // switched to a console
    seat.onDisableAck(7);
    EXPECT_EQ(seat.sendBehind(7, 0), -EAGAIN);  // not from there
}

TEST(XsessiondSeat, TheOneInFrontEndsWhileOthersWait) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisableAck(7);
    ASSERT_EQ(seat.take(9), 1);
    ops.calls.clear();
    seat.onDisconnect(9);                       // crashed: no hold asked for
    EXPECT_TRUE(seat.vacant());                 // the VT kept: the sign-in screen comes again
    EXPECT_EQ(ops.calls, V{});                  // (no "restore": no console in between)
    EXPECT_EQ(seat.take(10), 1);
}

TEST(XsessiondSeat, OneBehindEnds) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisableAck(7);
    ASSERT_EQ(seat.take(9), 1);
    seat.onDisconnect(7);                       // (signed out from behind, or crashed)
    EXPECT_FALSE(seat.isBehind(7));
    EXPECT_EQ(seat.owner(), 9);                 // the one in front is untouched
    ops.calls.clear();
    seat.onDisconnect(9);                       // nobody behind now: the console back
    EXPECT_EQ(ops.calls, V{"restore"});
    EXPECT_EQ(seat.state(), St::Idle);
}

TEST(XsessiondSeat, EndingOnItsWayBehind) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisconnect(7);                       // before its ack
    EXPECT_FALSE(seat.isBehind(7));
    EXPECT_TRUE(seat.vacant());                 // (the sign-in screen was coming anyway)
}

TEST(XsessiondSeat, NobodyComesAfterBehind) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisableAck(7);
    ops.calls.clear();
    seat.onTick(SeatController::kHoldMs);       // the sign-in screen never came
    EXPECT_EQ(ops.calls, V{"restore"});
    EXPECT_EQ(seat.state(), St::Idle);
    EXPECT_TRUE(seat.isBehind(7));              // still there, behind
    ops.calls.clear();
    EXPECT_EQ(seat.bringFront(7, SeatController::kHoldMs + 1), 1);   // the VT claimed again
    EXPECT_EQ(ops.calls, (V{"take 7", "resume 7", "enable 7"}));
}

TEST(XsessiondSeat, ConsoleSwitchWhileSomeoneIsBehind) {
    RecordingOps ops;
    SeatController seat(ops);
    ASSERT_EQ(seat.take(7), 1);
    ASSERT_EQ(seat.sendBehind(7, 0), 1);
    seat.onDisableAck(7);
    ASSERT_EQ(seat.take(9), 1);
    ops.calls.clear();
    seat.onReleaseRequest(10);                  // Ctrl+Alt+F1 from the sign-in screen
    seat.onDisableAck(9);
    seat.onAcquire();                           // and back
    EXPECT_EQ(ops.calls, (V{"disable 9", "quiesce 9", "release", "acquire", "resume 9", "enable 9"}));
    EXPECT_TRUE(seat.isBehind(7));              // the one behind never knew
}
