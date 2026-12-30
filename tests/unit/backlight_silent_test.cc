// The screen's brightness: kept from one start to the next, not mistaken for the user's
// choice while idle dims it; and a headless run's is a pretend one (setSilent()), which
// never reaches the machine's. The device here is a number, never this machine's own.

#include "xserver/backlight_service.h"
#include "xserver/config_service.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage&) {} }   // (the configuration tells the shell)

using fbx::xserver::BacklightService;
using fbx::xserver::ConfigService;

namespace {
std::atomic<int> g_light{29}, g_writes{0};   // (29: what this firmware starts at)

int readLight() noexcept { return g_light; }
bool writeLight(uint32_t level) noexcept { g_light = static_cast<int>(level); ++g_writes; return true; }
int readNone() noexcept { return -1; }
bool writeNone(uint32_t) noexcept { return false; }

template <class F> bool within(int ms, F ok) {
    for (int i = 0; i < ms / 10; ++i) {
        if (ok()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return ok();
}
std::string kept() { return ConfigService::get("backlight.level"); }
}  // namespace

TEST(Backlight, NeverSetHereIsLeftAlone) {
    BacklightService::init();
    EXPECT_EQ(g_writes, 0);
    EXPECT_EQ(BacklightService::getLevel(), 29u);
}

TEST(Backlight, TheUsersLevelIsKeptForTheNextStart) {
    BacklightService::setLevel(12);
    EXPECT_EQ(g_light, 12);
    EXPECT_EQ(kept(), "12");
    BacklightService::step(5);
    EXPECT_EQ(kept(), "17");
    g_light = 29;   // the machine started again
    BacklightService::init();
    EXPECT_EQ(g_light, 17);
}

TEST(Backlight, NeverStartsDark) {
    BacklightService::setLevel(0);
    EXPECT_EQ(g_light, 0);   // now, as asked
    BacklightService::init();
    EXPECT_EQ(g_light, 5);
}

TEST(Backlight, NonsenseInTheSettingsIsIgnored) {
    for (const char* bad : {"", "bright", "40x", "-3", "99999999999"}) {
        ConfigService::set("backlight.level", bad);
        g_light = 29;
        BacklightService::init();
        EXPECT_EQ(g_light, 29) << bad;
    }
    ConfigService::set("backlight.level", "400");
    BacklightService::init();
    EXPECT_EQ(g_light, 100);
}

TEST(Backlight, IdleDimmingIsntTheUsersChoice) {
    BacklightService::setLevel(50);
    BacklightService::setIdle(BacklightService::Idle::Dim);
    EXPECT_TRUE(within(2000, [] { return g_light == 15; }));
    EXPECT_EQ(kept(), "50");
    BacklightService::setIdle(BacklightService::Idle::Off);
    EXPECT_TRUE(within(2000, [] { return g_light == 0; }));
    BacklightService::setIdle(BacklightService::Idle::Active);
    EXPECT_TRUE(within(2000, [] { return g_light == 50; }));
    EXPECT_EQ(kept(), "50");

    // A brightness key while it's dimmed goes on from where it was, and that stays.
    BacklightService::setIdle(BacklightService::Idle::Dim);
    EXPECT_TRUE(within(2000, [] { return g_light == 15; }));
    BacklightService::step(5);
    EXPECT_EQ(g_light, 55);
    EXPECT_EQ(kept(), "55");
    BacklightService::setIdle(BacklightService::Idle::Active);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(g_light, 55);
}

// It isn't left dark when it was set between dimming and going off.
TEST(Backlight, SetWhileDimmedItComesBackToThat) {
    BacklightService::setLevel(50);
    BacklightService::setIdle(BacklightService::Idle::Dim);
    EXPECT_TRUE(within(2000, [] { return g_light == 15; }));
    BacklightService::setLevel(70);
    BacklightService::setIdle(BacklightService::Idle::Off);
    EXPECT_TRUE(within(2000, [] { return g_light == 0; }));
    BacklightService::setIdle(BacklightService::Idle::Active);
    EXPECT_TRUE(within(2000, [] { return g_light == 70; }));
    EXPECT_EQ(kept(), "70");
}

// Battery Saver's dimming isn't the user's choice: their own level stays kept, for the next
// start and for when it's put back, also when it's plugged in meanwhile.
TEST(Backlight, DimmedForNowItIsPutBack) {
    BacklightService::setLevel(90);                 // plugged in
    BacklightService::powerSourceChanged(true);
    BacklightService::setLevel(60);                 // on battery
    BacklightService::dimForNow(30);
    EXPECT_EQ(g_light, 30);
    EXPECT_EQ(ConfigService::get("backlight.level.battery"), "60");
    BacklightService::putBack();
    EXPECT_EQ(g_light, 60);

    BacklightService::dimForNow(30);
    BacklightService::powerSourceChanged(false);
    EXPECT_EQ(g_light, 30);                         // (it's still on)
    BacklightService::putBack();
    EXPECT_EQ(g_light, 90);
    EXPECT_EQ(kept(), "90");
    EXPECT_EQ(ConfigService::get("backlight.level.battery"), "60");

    // Darker already: left alone. Set by hand since: that stays.
    BacklightService::setLevel(20);
    BacklightService::dimForNow(30);
    EXPECT_EQ(g_light, 20);
    BacklightService::putBack();
    EXPECT_EQ(g_light, 20);
    BacklightService::setLevel(90);
    BacklightService::dimForNow(30);
    BacklightService::setLevel(50);
    BacklightService::putBack();
    EXPECT_EQ(g_light, 50);
}

TEST(Backlight, WithoutADeviceNothingIsSet) {
    BacklightService::setDevice({readNone, writeNone});
    ConfigService::set("backlight.level", "40");
    g_writes = 0;
    BacklightService::init();
    EXPECT_EQ(g_writes, 0);
    BacklightService::setDevice({readLight, writeLight});
}

// Last: setSilent() can't be undone.
TEST(BacklightSilent, NeverReachesTheMachinesBacklight) {
    BacklightService::setSilent();
    g_writes = 0;
    EXPECT_EQ(BacklightService::getLevel(), 80u);   // the pretend one's start
    BacklightService::setLevel(40);
    BacklightService::step(5);
    EXPECT_EQ(BacklightService::getLevel(), 45u);
    EXPECT_TRUE(BacklightService::hasDevice());     // dimmed by it, not the picture

    // Idle on it, and back to where it was.
    BacklightService::setIdle(BacklightService::Idle::Dim);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 13u; }));
    BacklightService::setIdle(BacklightService::Idle::Off);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 0u; }));
    BacklightService::setIdle(BacklightService::Idle::Active);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 45u; }));
    EXPECT_EQ(g_writes, 0);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    // Settings of its own, not the user's.
    char home[] = "/tmp/fbx-backlight-XXXXXX";
    if (!::mkdtemp(home)) return 1;
    ::setenv("HOME", home, 1);
    ::unsetenv("XDG_CONFIG_HOME");
    BacklightService::setDevice({readLight, writeLight});
    return RUN_ALL_TESTS();
}
