// Game controllers: found when they're plugged in, let go when they're pulled out. A pipe stands
// in for the device (its axes can't be asked of a pipe: the buttons are what's tested).

#include "xserver/gamepad_manager.h"

#include <dev/evdev/input.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

using fbx::shared::InputEventType;
using fbx::xserver::GamepadManager;

namespace {

struct Pads : ::testing::Test {
    std::vector<int> there;                  // the kernel's numbers
    std::map<int, int> tail;                 // N → where the "device" writes
    std::vector<int> closed;
    int opens = 0;
    bool refuse = false;
    GamepadManager pads{{[this] { return there; },
                         [this](int n) {
                             ++opens;
                             if (refuse) return -1;
                             int p[2];
                             if (::pipe2(p, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
                             tail[n] = p[1];
                             return p[0];
                         },
                         [this](int fd) { closed.push_back(fd); ::close(fd); }}};
    void press(int n, uint16_t code, int32_t value) {
        input_event ev{};
        ev.type = EV_KEY;
        ev.code = code;
        ev.value = value;
        ASSERT_EQ(::write(tail[n], &ev, sizeof(ev)), static_cast<ssize_t>(sizeof(ev)));
    }
};

}  // namespace

TEST_F(Pads, ComesAndGoes) {
    EXPECT_TRUE(pads.look().empty());
    there = {9};
    const auto fresh = pads.look();
    ASSERT_EQ(fresh.size(), 1u);
    EXPECT_TRUE(pads.look().empty()) << "opened twice";
    EXPECT_EQ(opens, 1);

    press(9, BTN_GAMEPAD, 1);
    press(9, KEY_A, 1);                      // not one of its buttons
    auto got = pads.read(fresh[0]);
    EXPECT_FALSE(got.gone);
    ASSERT_EQ(got.messages.size(), 1u);
    EXPECT_EQ(got.messages[0].type_, InputEventType::GamepadButton);
    EXPECT_EQ(got.messages[0].value_a_, BTN_GAMEPAD);
    EXPECT_EQ(got.messages[0].value_b_, 1);

    // Pulled out with the button down: said once, and the button is let go.
    ::close(tail[9]);
    got = pads.read(fresh[0]);
    EXPECT_TRUE(got.gone);
    const auto left = pads.drop(fresh[0]);
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0].value_a_, BTN_GAMEPAD);
    EXPECT_EQ(left[0].value_b_, 0);
    EXPECT_EQ(closed, std::vector<int>{fresh[0]});
    EXPECT_TRUE(pads.fds().empty());

    // And in again, at another place: the first controller still.
    there = {11};
    const auto again = pads.look();
    ASSERT_EQ(again.size(), 1u);
    press(11, BTN_GAMEPAD, 1);
    got = pads.read(again[0]);
    ASSERT_EQ(got.messages.size(), 1u);
    EXPECT_EQ(got.messages[0].modifiers_, 0u);
    ::close(tail[11]);
}

TEST_F(Pads, OneThatCannotBeOpenedIsNotAskedForAlways) {
    there = {4};
    refuse = true;
    for (int i = 0; i < 30; ++i) EXPECT_TRUE(pads.look().empty());
    EXPECT_GE(opens, 2);
    EXPECT_LE(opens, 5);
    there = {};
    (void)pads.look();
    there = {4};
    refuse = false;
    EXPECT_EQ(pads.look().size(), 1u) << "another one, plugged in there";
    ::close(tail[4]);
}

TEST(Gamepads, AsksTheKernelWithoutOpeningAny) {
    (void)GamepadManager::plugged();         // (whatever is there)
}
