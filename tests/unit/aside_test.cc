// A thread that can't be started now is started later: it never ends the desktop.
#include "xserver/aside.h"

#include <atomic>
#include <gtest/gtest.h>
#include <string>

using namespace fbx::xserver;

namespace {
bool soon(const std::function<bool()>& is) {
    for (int i = 0; i < 500 && !is(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return is();
}
}  // namespace

TEST(Aside, RunsWithWhatItWasGiven) {
    std::atomic<int> sum{0};
    aside([&sum](std::unique_ptr<int> a, int b) { sum = *a + b; }, std::make_unique<int>(40), 2);     // (moved in, as with std::thread)
    EXPECT_TRUE(soon([&] { return sum == 42; }));
}

TEST(Aside, NoThreadToBeHadIsOnlyLater) {
    std::atomic<int> refused{0}, ran{0};
    std::atomic<bool> room{false};
    auto& a = *new Aside([&](const std::function<void()>& w) {
        if (!room) { ++refused; throw std::system_error(ENOMEM, std::generic_category(), "thread constructor failed"); }
        std::thread(w).detach();
    });
    const auto me = std::this_thread::get_id();
    std::atomic<bool> here{false};
    for (int i = 0; i < 20; ++i) a.run([&] { if (std::this_thread::get_id() == me) here = true; ++ran; });
    EXPECT_TRUE(soon([&] { return refused > 21; }));          // (it keeps trying)
    EXPECT_EQ(ran, 0);
    room = true;
    EXPECT_TRUE(soon([&] { return ran == 20; }));             // none lost
    EXPECT_FALSE(here);                                       // and never on the caller's thread
}
