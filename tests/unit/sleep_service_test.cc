// SleepService: lock, a locked (or dark) frame shown, then the suspend; never
// the suspend first, and not twice at once.

#include "xserver/sleep_service.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using fbx::xserver::SleepService;

namespace {
struct Fake {
    std::mutex m;
    std::vector<std::string> said;
    std::atomic<bool> locked{false}, greeter{false}, shown_secure{false};
    std::atomic<uint64_t> secure{0};
    std::atomic<bool> draws{true};        // the compositor shows frames
    std::atomic<int> suspends{0};
    std::atomic<int> result{0};

    void say(const std::string& s) { std::lock_guard<std::mutex> lk(m); said.push_back(s); }
    SleepService::Hooks hooks(uint32_t wait_ms = 2000) {
        SleepService::Hooks h;
        h.at_greeter = [this] { return greeter.load(); };
        h.lock = [this] { locked = true; say("lock"); };
        // A redraw: shown at once, locked if it's locked by then.
        h.redraw = [this] {
            if (draws && locked) { ++secure; shown_secure = true; }
        };
        h.secure_frames = [this] { return secure.load(); };
        h.secure_now = [this] { return shown_secure.load(); };
        h.suspend = [this] {
            say(secure.load() > 0 || greeter || shown_secure ? "suspend after a safe frame" : "suspend unsafe");
            ++suspends;
            return result.load();
        };
        h.wait_ms = wait_ms;
        return h;
    }
};
}  // namespace

TEST(SleepService, LocksThenWaitsForALockedFrameThenSuspends) {
    Fake f;
    SleepService::init(f.hooks());
    ASSERT_TRUE(SleepService::now("test"));
    SleepService::join();
    ASSERT_EQ(f.said.size(), 2u);
    EXPECT_EQ(f.said[0], "lock");
    EXPECT_EQ(f.said[1], "suspend after a safe frame");
}

TEST(SleepService, AtTheGreeterNoLock) {
    Fake f;
    f.greeter = true;
    SleepService::init(f.hooks());
    ASSERT_TRUE(SleepService::now("test"));
    SleepService::join();
    ASSERT_EQ(f.said.size(), 1u);
    EXPECT_EQ(f.said[0], "suspend after a safe frame");
}

TEST(SleepService, AlreadyDarkDoesNotWait) {
    // A dark screen is drawn once and not again: waiting would only time out.
    Fake f;
    f.draws = false;
    f.shown_secure = true;
    SleepService::init(f.hooks(5000));
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(SleepService::now("test"));
    SleepService::join();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(1000));
    EXPECT_EQ(f.suspends.load(), 1);
}

TEST(SleepService, AStuckScreenStillSleepsAfterTheWait) {
    // Nothing drawn: suspends anyway once the wait is up, not never.
    Fake f;
    f.draws = false;
    SleepService::init(f.hooks(200));
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(SleepService::now("test"));
    SleepService::join();
    EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(200));
    EXPECT_EQ(f.suspends.load(), 1);
    EXPECT_EQ(f.said.back(), "suspend unsafe");
}

TEST(SleepService, OneAtATime) {
    Fake f;
    f.draws = false;
    SleepService::init(f.hooks(300));
    ASSERT_TRUE(SleepService::now("first"));
    EXPECT_FALSE(SleepService::now("second"));   // while the first waits
    SleepService::join();
    EXPECT_EQ(f.suspends.load(), 1);
    EXPECT_TRUE(SleepService::now("later"));     // and again once it's done
    SleepService::join();
    EXPECT_EQ(f.suspends.load(), 2);
}

TEST(SleepService, ARefusedSuspendFreesIt) {
    Fake f;
    f.result = -16;   // EBUSY: xsessiond's 5 s
    SleepService::init(f.hooks());
    ASSERT_TRUE(SleepService::now("test"));
    SleepService::join();
    EXPECT_TRUE(SleepService::now("again"));
    SleepService::join();
    EXPECT_EQ(f.suspends.load(), 2);
}
