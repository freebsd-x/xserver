// EventLoop::rearmTimers: on FreeBSD a periodic kqueue timer that comes due while
// suspend has every process stopped never fires again (resume_all_proc doesn't call
// kqtimer_proc_continue), and the compositor's frame timer was lost with it: the
// screen stayed black after waking until the mouse moved. Re-adding each timer
// starts it again. (The kernel's loss itself needs a real suspend; this checks
// that re-arming counts every timer and leaves them firing at their intervals.)
#include "xserver/event_loop.h"
#include "xserver/loop_watch.h"
#include "xserver/warm_pages.h"
#include <gtest/gtest.h>
#include <chrono>
#include <thread>
#include <chrono>

namespace fbx::xserver {
namespace {

TEST(EventLoopRearm, NothingToRearmWithoutTimers) {
    auto loop = EventLoop::create();
    ASSERT_TRUE(loop.has_value());
    EXPECT_EQ((*loop)->rearmTimers(), 0);
}

TEST(EventLoopRearm, EveryTimerStartsAgainAndKeepsFiring) {
    auto created = EventLoop::create();
    ASSERT_TRUE(created.has_value());
    EventLoop& loop = **created;
    int fast = 0, slow = 0;
    bool rearmed = false;
    ASSERT_TRUE(loop.addTimer(1, 5, [&] {
        ++fast;
        // Halfway, as the VT-return handler does: then ten more ticks.
        if (fast == 10 && !rearmed) {
            EXPECT_EQ(loop.rearmTimers(), 2);
            rearmed = true;
        }
        if (fast >= 20) loop.stop();
    }).has_value());
    ASSERT_TRUE(loop.addTimer(2, 1000, [&] { ++slow; }).has_value());
    const auto start = std::chrono::steady_clock::now();
    loop.run();
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(rearmed);
    EXPECT_EQ(fast, 20);
    EXPECT_EQ(slow, 0);   // (still its own interval: 1 s, not the 5 ms one's)
    EXPECT_LT(took, std::chrono::milliseconds(900));
}

// A desktop that stood still says so, once in a while, and what it was at.
TEST(LoopWatchTest, SaysWhatItStoodStillFor) {
    using ms = LoopWatch::ms;
    const LoopWatch::Clock::time_point t{std::chrono::hours(1)};
    LoopWatch w;
    EXPECT_FALSE(w.did("timer", 1, t, t + ms(249), ms(9)));
    EXPECT_EQ("the desktop stood still for 580 ms: descriptor 23, working for 3 ms of it", w.did("descriptor", 23, t, t + ms(580), ms(3)));
    EXPECT_FALSE(w.did("timer", 1, t + ms(600), t + ms(900), ms(300)));        // (not a line each time)
    EXPECT_FALSE(w.woke(t + ms(10900), t + ms(10920), ms(16)));                // (on time)
    EXPECT_EQ("the desktop stood still for 284 ms: it woke late (and 1 more since the last line)",
              w.woke(t + ms(11000), t + ms(11300), ms(16)));
    EXPECT_EQ("the desktop stood still for 484 ms: it woke late, with 5 pages read from disk", w.woke(t + ms(22000), t + ms(22500), ms(16), 5));
    EXPECT_FALSE(w.woke(t + ms(30000), t + ms(90000), ms(16)));                // (the computer slept)
}

// What was in use once is touched from then on, and nothing else is read in.
TEST(WarmPagesTest, KeepsWhatWasUsed) {
    const size_t page = static_cast<size_t>(::getpagesize());
    void* at = ::mmap(nullptr, 64 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    ASSERT_NE(MAP_FAILED, at);
    auto* bytes = static_cast<volatile char*>(at);
    WarmPages w;
    EXPECT_EQ(0u, w.keep(at, 64 * page));
    bytes[3 * page] = 1;
    bytes[40 * page] = 1;
    EXPECT_EQ(2u, w.keep(at, 64 * page));
    ASSERT_EQ(0, ::munmap(at, 64 * page));                       // (dropped, and there again)
    ASSERT_EQ(at, ::mmap(at, 64 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0));
    EXPECT_EQ(2u, w.keep(at, 64 * page));
    std::vector<char> in(64);
    ASSERT_EQ(0, ::mincore(at, 64 * page, in.data()));
    EXPECT_TRUE(in[3] & MINCORE_INCORE);
    EXPECT_FALSE(in[20] & MINCORE_INCORE);
    (void)::munmap(at, 64 * page);
    EXPECT_GT(w.keepCode(), 10u);                                // (this program's own)
}

TEST(LoopWatchTest, TheLoopTellsItsLog) {
    auto created = EventLoop::create();
    ASSERT_TRUE(created.has_value());
    EventLoop& loop = **created;
    ASSERT_TRUE(loop.addTimer(7, 5, [&] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); loop.stop(); }).has_value());
    testing::internal::CaptureStderr();
    loop.run();
    const std::string said = testing::internal::GetCapturedStderr();
    EXPECT_NE(std::string::npos, said.find("[loop] the desktop stood still for 3")) << said;
    EXPECT_NE(std::string::npos, said.find("timer 7, working for")) << said;
}

}  // namespace
}  // namespace fbx::xserver

// The frame timer goes slowly while the screen is dark, and quickly again at once.
TEST(EventLoopInterval, ChangesWhileItRuns) {
    using namespace std::chrono;
    fbx::xserver::EventLoop loop;
    int quick = 0, slow = 0;
    steady_clock::time_point since;
    milliseconds slowly{};
    ASSERT_TRUE(loop.addTimer(1, 5, [&] {
        if (quick < 3) {
            if (++quick == 3) { loop.setInterval(1, 100); since = steady_clock::now(); }
        } else if (++slow == 3) {
            slowly = duration_cast<milliseconds>(steady_clock::now() - since);
            loop.setInterval(1, 5);
            since = steady_clock::now();
        } else if (slow == 6) {
            loop.stop();
        }
    }));
    loop.setInterval(9, 5);                           // (there's no such timer)
    loop.run();
    EXPECT_GE(slowly.count(), 270);                   // three of 100 ms, not of 5
    EXPECT_LT(steady_clock::now() - since, milliseconds(270));
}

// A stop that comes while the desktop is still starting: run() used to forget it, and the
// desktop outlived the service that had asked it to end.
TEST(EventLoopStop, BeforeRunIsntLost) {
    fbx::xserver::EventLoop loop;
    int ticks = 0;
    ASSERT_TRUE(loop.addTimer(1, 200, [&] { if (++ticks == 5) loop.stop(); }));   // (so a lost one ends too)
    loop.stop();
    loop.run();
    EXPECT_EQ(ticks, 0);
}

TEST(EventLoopStop, WakesASleepingLoop) {
    fbx::xserver::EventLoop loop;
    std::thread later([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); loop.stop(); });
    loop.run();                                       // (nothing else would ever wake it)
    later.join();
    SUCCEED();
}
