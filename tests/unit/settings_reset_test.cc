// "Reset my settings" (include/xserver/settings_reset.h).
#include "xserver/settings_reset.h"
#include <gtest/gtest.h>
#include <unistd.h>

using namespace fbx::xserver::reset;

namespace {
constexpr int64_t kNow = 1'800'000'000;
struct Home : ::testing::Test {
    fs::path h;
    Places p;
    void SetUp() override {
        char t[] = "/tmp/fbx-reset.XXXXXX";
        h = ::mkdtemp(t);
        p = {h / "config", h / "desktop", h / "state"};
        put("config/config", "wallpaper=/a=b.jpg\nprivacy.camera_blocked=1\nscreenlock.enabled=1\ndock.position=left\na11y.screen_reader=1\n"
                             "welcome.done=1\nkeymap.layout=kr\nmime.default.text/plain=x\n");
        put("config/account-picture", "me");
        put("config/media-folders", "m");
        put("config/app-settings/com.freebsdx.browser/zoom", "150");
        put("config/app-settings/com.freebsdx.assistant/server", "mine");
        for (const char* n : {"theme", "app-permissions", "locale", "keychain", "proxy", "notifications"}) put(std::string("desktop/") + n, n);
        put("state/shell/recent-files", "r");
        put("state/freebsdx.log", "log");
    }
    void TearDown() override { std::error_code ec; fs::remove_all(h, ec); }
    void put(const std::string& f, const std::string& t) const { fs::create_directories((h / f).parent_path()); std::ofstream(h / f) << t; }
    std::string get(const std::string& f) const {
        std::ifstream in(h / f);
        std::ostringstream o;
        o << in.rdbuf();
        return in ? o.str() : "(none)";
    }
    bool there(const std::string& f) const { return fs::exists(h / f); }
};
}  // namespace

TEST_F(Home, NothingAskedNothingDone) {
    EXPECT_EQ(apply(p, kNow), "");
    EXPECT_TRUE(there("desktop/theme"));
    EXPECT_EQ(lastReset(p, kNow), 0);
    EXPECT_FALSE(ask(p, What::PutBack, kNow));
}

TEST_F(Home, SettingsGoAndTheRestStays) {
    ASSERT_TRUE(ask(p, What::Reset, kNow));
    EXPECT_TRUE(there("desktop/theme"));                  // (not before the next start)
    EXPECT_NE(apply(p, kNow + 5).find("Settings reset"), std::string::npos);
    EXPECT_EQ(get("config/config"), "a11y.screen_reader=1\nkeymap.layout=kr\nprivacy.camera_blocked=1\nscreenlock.enabled=1\nwelcome.done=1\n");
    for (const char* gone : {"desktop/theme", "desktop/app-permissions", "config/media-folders", "config/app-settings/com.freebsdx.browser", "state/shell"})
        EXPECT_FALSE(there(gone)) << gone;
    for (const char* kept : {"desktop/locale", "desktop/keychain", "desktop/proxy", "desktop/notifications", "config/account-picture",
                             "config/app-settings/com.freebsdx.assistant/server", "state/freebsdx.log"}) EXPECT_TRUE(there(kept)) << kept;
    EXPECT_EQ(lastReset(p, kNow + 5), kNow);
    EXPECT_EQ(apply(p, kNow + 9), "");                    // once
}

TEST_F(Home, PutBackAsItWasButNoLessSafe) {
    const std::string before = get("config/config");
    ask(p, What::Reset, kNow);
    apply(p, kNow);
    put("config/config", "privacy.mic_blocked=1\nprivacy.camera_blocked=1\nwelcome.done=1\ndock.position=right\nkeymap.layout=us\n");
    put("desktop/theme", "new");
    put("config/app-settings/com.freebsdx.browser/zoom", "80");
    ASSERT_TRUE(ask(p, What::PutBack, kNow + 100));
    EXPECT_NE(apply(p, kNow + 100).find("are back"), std::string::npos);
    EXPECT_EQ(get("config/config"), "dock.position=left\nkeymap.layout=us\nmime.default.text/plain=x\nprivacy.camera_blocked=1\nprivacy.mic_blocked=1\n"
                                    "wallpaper=/a=b.jpg\nwelcome.done=1\n");
    EXPECT_EQ(get("desktop/theme"), "theme");
    EXPECT_EQ(get("config/app-settings/com.freebsdx.browser/zoom"), "150");
    EXPECT_EQ(get("state/shell/recent-files"), "r");
    EXPECT_EQ(lastReset(p, kNow + 100), 0);
}

TEST_F(Home, GoesOnAfterAPowerCut) {
    ask(p, What::Reset, kNow);
    const std::string s = "state/before-reset/" + std::to_string(kNow) + "/";
    put(s + "config", get("config/config"));              // got as far as this, and the first of the moves
    put("config/config", "welcome.done=1\n");
    fs::rename(h / "desktop/theme", h / (s + "theme"));
    EXPECT_EQ(lastReset(p, kNow), 0);                     // (half of it isn't offered)
    apply(p, kNow + 60);
    EXPECT_EQ(get("config/config").find("wallpaper"), std::string::npos);
    EXPECT_NE(get("config/config").find("privacy.camera_blocked=1"), std::string::npos);
    EXPECT_FALSE(there("desktop/app-permissions"));
    EXPECT_NE(get(s + "config").find("wallpaper=/a=b.jpg"), std::string::npos);
    EXPECT_EQ(get(s + "theme"), "theme");
}

TEST_F(Home, KeptForThirtyDays) {
    ask(p, What::Reset, kNow);
    apply(p, kNow);
    apply(p, kNow + 29 * 86400);
    EXPECT_EQ(lastReset(p, kNow + 29 * 86400), kNow);
    apply(p, kNow + 30 * 86400);
    EXPECT_EQ(lastReset(p, kNow + 30 * 86400), 0);
    EXPECT_FALSE(there("state/before-reset/" + std::to_string(kNow)));
}

TEST_F(Home, AWordThatMakesNoSense) {
    for (const char* w : {"", "reset", "reset ../../x\n", "back 5\n", "erase 1800000000\n"}) {
        put("state/reset-asked", w);
        (void)apply(p, kNow);
        EXPECT_FALSE(there("state/reset-asked")) << w;
        EXPECT_TRUE(there("desktop/theme")) << w;
    }
}
