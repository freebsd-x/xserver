#include "xserver/close_requests.h"
#include <gtest/gtest.h>

using fbx::xserver::CloseRequests;
using Clock = CloseRequests::Clock;
using namespace std::chrono_literals;

TEST(CloseRequests, AWindowThatDoesntAskIsClosed) {
    CloseRequests r;
    EXPECT_EQ(r.onClose(7, Clock::now()), CloseRequests::Do::Close);
}

TEST(CloseRequests, AWindowThatAsksIsAskedEachTimeItAnswers) {
    CloseRequests r;
    r.asks(7);
    const auto t = Clock::now();
    EXPECT_EQ(r.onClose(7, t), CloseRequests::Do::Ask);
    r.answered(7);                                   // "got it" (then: Cancel)
    EXPECT_EQ(r.onClose(7, t + 1h), CloseRequests::Do::Ask) << "an answered request is never forced";
}

TEST(CloseRequests, AnAppThatDoesntAnswerIsClosedOnTheNextCloseAfterThreeSeconds) {
    CloseRequests r;
    r.asks(7);
    const auto t = Clock::now();
    EXPECT_EQ(r.onClose(7, t), CloseRequests::Do::Ask);
    EXPECT_EQ(r.onClose(7, t + 1s), CloseRequests::Do::Ask) << "a quick second click still asks";
    EXPECT_EQ(r.onClose(7, t + 2s), CloseRequests::Do::Ask);
    EXPECT_EQ(r.onClose(7, t + 3s), CloseRequests::Do::Close) << "counted from the first request";
}

TEST(CloseRequests, AForgottenIdStartsOver) {
    CloseRequests r;
    r.asks(7);
    (void)r.onClose(7, Clock::now());
    r.forget(7);
    EXPECT_EQ(r.onClose(7, Clock::now()), CloseRequests::Do::Close) << "a new window on the id didn't ask";
    r.asks(7);
    EXPECT_EQ(r.onClose(7, Clock::now() + 10s), CloseRequests::Do::Ask) << "nor is an old request held against it";
}

TEST(CloseRequests, WaitingLeavesOutTheOnesThatHangAndThoseGone) {
    CloseRequests r;
    r.asks(9);
    r.asks(7);
    const auto t = Clock::now();
    EXPECT_EQ(r.waiting(t), (std::vector<uint32_t>{7, 9}));
    (void)r.onClose(7, t);
    (void)r.onClose(9, t);
    r.answered(7);                                   // its question is on the screen
    EXPECT_EQ(r.waiting(t + 1s), (std::vector<uint32_t>{7, 9}));
    EXPECT_EQ(r.waiting(t + 3s), (std::vector<uint32_t>{7})) << "one that doesn't answer isn't waited for";
    EXPECT_EQ(r.waiting(t + 1h), (std::vector<uint32_t>{7})) << "a person may take their time";
    r.forget(7);
    EXPECT_TRUE(r.waiting(t + 1h).empty());
}
