// A headless run's backlight is a pretend one: BacklightService::setSilent()
// keeps keys, clients and idle dimming working on a level in memory and never
// runs backlight(8). A fake `backlight` first in PATH records every run; the
// first half shows it is what a normal run would reach.

#include "xserver/backlight_service.h"
#include <gtest/gtest.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>

using fbx::xserver::BacklightService;

namespace {
std::string g_dir, g_log;

bool ran() { return ::access(g_log.c_str(), F_OK) == 0; }

template <class F> bool within(int ms, F ok) {
    for (int i = 0; i < ms / 10; ++i) {
        if (ok()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return ok();
}
}  // namespace

// One test: setSilent() can't be undone, so the normal run comes first.
TEST(BacklightSilent, NeverReachesTheMachinesBacklight) {
    char tmpl[] = "/tmp/fbx-backlight-XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    g_dir = tmpl;
    g_log = g_dir + "/ran";
    {
        std::ofstream f(g_dir + "/backlight");
        f << "#!/bin/sh\necho \"$@\" >> " << g_log << "\necho 'brightness: 55'\n";
    }
    ASSERT_EQ(::chmod((g_dir + "/backlight").c_str(), 0755), 0);
    std::string path = g_dir + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "/bin:/usr/bin");
    ::setenv("PATH", path.c_str(), 1);

    // A normal run reaches backlight(8) (here, the fake).
    EXPECT_EQ(BacklightService::getLevel(), 55u);
    EXPECT_TRUE(ran());
    ::unlink(g_log.c_str());

    BacklightService::setSilent();
    EXPECT_EQ(BacklightService::getLevel(), 80u);   // the pretend one's start
    BacklightService::setLevel(40);
    BacklightService::step(5);
    EXPECT_EQ(BacklightService::getLevel(), 45u);
    EXPECT_TRUE(BacklightService::hasDevice());     // dimmed by it, not the picture

    // Idle dimming works on it: 30% of where it was, then back.
    BacklightService::setIdle(BacklightService::Idle::Dim);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 13u; }));
    BacklightService::setIdle(BacklightService::Idle::Off);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 0u; }));
    BacklightService::setIdle(BacklightService::Idle::Active);
    EXPECT_TRUE(within(2000, [] { return BacklightService::getLevel() == 45u; }));

    EXPECT_FALSE(ran()) << "a silent run ran backlight(8)";
    ::unlink(g_log.c_str());
    ::unlink((g_dir + "/backlight").c_str());
    ::rmdir(g_dir.c_str());
}
