#include "xserver/sign_in_guard.h"
#include "xserver/peer_identity.h"

#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

using fbx::xserver::SignInGuard;

TEST(SignInGuard, WrongTriesLockAnAddressOutLongerEachTime) {
    SignInGuard g;
    int64_t now = 1'000'000;
    const auto wrong = [&](const char* who) { if (!g.begin(who, now)) return false; g.done(who, SignInGuard::Wrong, now); return true; };
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(wrong("10.0.0.9")) << i;
    EXPECT_FALSE(g.begin("10.0.0.9", now)) << "the sixth isn't heard";
    EXPECT_EQ(g.lockedFor("10.0.0.9", now), 60'000);
    EXPECT_TRUE(wrong("10.0.0.7")) << "another address isn't held to it";
    now += 59'999;
    EXPECT_FALSE(g.begin("10.0.0.9", now));
    now += 1;
    // Out again, and wrong five more times: twice as long.
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(wrong("10.0.0.9")) << i;
    EXPECT_EQ(g.lockedFor("10.0.0.9", now), 120'000);
    // ... up to an hour, however often.
    for (int round = 0; round < 12; ++round) {
        now += g.lockedFor("10.0.0.9", now);
        for (int i = 0; i < 5; ++i) EXPECT_TRUE(wrong("10.0.0.9"));
    }
    EXPECT_EQ(g.lockedFor("10.0.0.9", now), 3'600'000);
}

TEST(SignInGuard, TheRightPasswordClearsTheCount) {
    SignInGuard g;
    int64_t now = 5;
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(g.begin("a", now)); g.done("a", SignInGuard::Wrong, now); }
    ASSERT_TRUE(g.begin("a", now));
    g.done("a", SignInGuard::Right, now);
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(g.begin("a", now)); g.done("a", SignInGuard::Wrong, now); }
    EXPECT_TRUE(g.begin("a", now)) << "four wrong after a right one isn't five";
    g.done("a", SignInGuard::Gone, now);
    EXPECT_EQ(g.lockedFor("a", now), 0) << "going away without a password isn't a wrong one";
    // A lock doesn't end because the right password is known: nothing is heard meanwhile.
    ASSERT_TRUE(g.begin("a", now));
    g.done("a", SignInGuard::Wrong, now);
    EXPECT_FALSE(g.begin("a", now));
}

TEST(SignInGuard, OnlySoManyAtOnce) {
    SignInGuard g;
    EXPECT_TRUE(g.begin("a", 0));
    EXPECT_TRUE(g.begin("a", 0));
    EXPECT_FALSE(g.begin("a", 0)) << "two from one address";
    EXPECT_TRUE(g.begin("b", 0));
    EXPECT_TRUE(g.begin("c", 0));
    EXPECT_FALSE(g.begin("d", 0)) << "four in all";
    g.done("a", SignInGuard::Gone, 0);
    EXPECT_TRUE(g.begin("d", 0));
    g.done("a", SignInGuard::Right, 0);
    g.done("b", SignInGuard::Right, 0);
    g.done("c", SignInGuard::Right, 0);
    g.done("d", SignInGuard::Right, 0);
    EXPECT_TRUE(g.begin("a", 0)) << "signed in, they're no longer signing in";
}

TEST(SignInGuard, ForgetsTheQuietButNotTheLocked) {
    SignInGuard::Limits l;
    l.addresses = 8;
    SignInGuard g(l);
    for (int i = 0; i < 5; ++i) { ASSERT_TRUE(g.begin("bad", 0)); g.done("bad", SignInGuard::Wrong, 0); }
    // A flood of other addresses doesn't push a locked one out of mind.
    for (int i = 0; i < 100; ++i) {
        const std::string who = "x" + std::to_string(i);
        ASSERT_TRUE(g.begin(who, 1 + i)) << i;
        g.done(who, SignInGuard::Wrong, 1 + i);
    }
    EXPECT_FALSE(g.begin("bad", 200));
    // Wrong four times, then quiet for an hour: afresh.
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(g.begin("slow", 300)); g.done("slow", SignInGuard::Wrong, 300); }
    for (int i = 0; i < 4; ++i) { ASSERT_TRUE(g.begin("slow", 300 + 3'600'000)) << i; g.done("slow", SignInGuard::Wrong, 300 + 3'600'000); }
    EXPECT_TRUE(g.begin("slow", 300 + 3'600'000));
}

TEST(DesktopSocket, IsForItsUserAndRoot) {
    using fbx::xserver::peer::mayUseTheDesktop;
    EXPECT_TRUE(mayUseTheDesktop(1001, 1001));
    EXPECT_TRUE(mayUseTheDesktop(0, 1001)) << "xsessiond";
    EXPECT_FALSE(mayUseTheDesktop(1002, 1001)) << "another user of the computer";
    EXPECT_FALSE(mayUseTheDesktop(1001, 0));
    // A real pair of sockets of our own: we're our own user.
    int pair[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    EXPECT_TRUE(fbx::xserver::peer::isOurUserOrRoot(pair[0]));
    ::close(pair[0]);
    ::close(pair[1]);
    EXPECT_FALSE(fbx::xserver::peer::isOurUserOrRoot(-1));
}
