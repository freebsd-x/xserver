// Each app's data folder (shared/app_data.h): where it is, and the old files moved
// into it once; where both are there, nothing lost.
#include "shared/app_data.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
namespace appdata = fbx::shared::appdata;

namespace {

class AppData : public ::testing::Test {
protected:
    void SetUp() override {
        char t[] = "/tmp/app-data-test.XXXXXX";
        ASSERT_NE(::mkdtemp(t), nullptr);
        home_ = t;
        ::setenv("HOME", t, 1);
        ::unsetenv("XDG_DATA_HOME");
        ::unsetenv("XDG_CACHE_HOME");
    }
    void TearDown() override { fs::remove_all(home_); }
    void put(const std::string& rel, const std::string& text) {
        fs::create_directories((home_ / rel).parent_path());
        std::ofstream(home_ / rel) << text;
    }
    std::string read(const fs::path& p) {
        std::ifstream f(p);
        return {std::istreambuf_iterator<char>(f), {}};
    }
    fs::path home_;
};

TEST_F(AppData, EachAppHasItsOwnFolder) {
    EXPECT_EQ(appdata::data("com.freebsdx.notes", "notes"), home_.string() + "/.local/share/freebsdx/com.freebsdx.notes/notes");
    EXPECT_EQ(appdata::cache("com.freebsdx.weather", "reports"), home_.string() + "/.cache/freebsdx/com.freebsdx.weather/reports");
    EXPECT_EQ(appdata::desktop("theme"), home_.string() + "/.local/share/freebsdx/desktop/theme");
    EXPECT_TRUE(fs::is_directory(home_ / ".local/share/freebsdx/com.freebsdx.notes"));
    EXPECT_EQ(fs::status(home_ / ".local/share/freebsdx/com.freebsdx.notes").permissions() & fs::perms::all, fs::perms::owner_all);
}

TEST_F(AppData, XdgFoldersAreHonoured) {
    ::setenv("XDG_DATA_HOME", (home_ / "d").c_str(), 1);
    ::setenv("XDG_CACHE_HOME", (home_ / "c").c_str(), 1);
    EXPECT_EQ(appdata::dataDir("org.example.hello"), (home_ / "d/freebsdx/org.example.hello").string());
    EXPECT_EQ(appdata::cacheDir("org.example.hello"), (home_ / "c/freebsdx/org.example.hello").string());
    ::setenv("XDG_DATA_HOME", "relative", 1);   // (not a path from the root: ignored)
    EXPECT_EQ(appdata::dataRoot(), home_.string() + "/.local/share/freebsdx");
}

TEST_F(AppData, AnIdThatIsNoFolderNameIsntUsedAsOne) {
    for (const char* bad : {"", ".", "..", "../x", "a/b", ".hidden"}) EXPECT_FALSE(appdata::fits(bad)) << bad;
    EXPECT_TRUE(appdata::fits("com.freebsdx.mail"));
    EXPECT_EQ(appdata::dataDir("../../etc"), home_.string() + "/.local/share/freebsdx/unknown");
}

TEST_F(AppData, OldFilesAreMovedOnce) {
    put(".freebsdx-theme", "dark");
    put(".freebsdx/notes/1.note", "hello");
    put(".freebsdx-mail/accounts", "a");
    appdata::moveOld();
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme"), "dark");
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/com.freebsdx.notes/notes/1.note"), "hello");
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/com.freebsdx.mail/mail/accounts"), "a");
    EXPECT_FALSE(fs::exists(home_ / ".freebsdx-theme"));
    EXPECT_FALSE(fs::exists(home_ / ".freebsdx"));               // (emptied: gone)
    appdata::moveOld();                                          // (again: nothing to do)
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme"), "dark");
}

// (Where both are there: a program from before the move kept writing the old place.)
TEST_F(AppData, ANewerOldCopyIsUsedAndTheOneItReplacesKept) {
    put(".local/share/freebsdx/desktop/theme", "new");
    put(".freebsdx-theme", "newer");
    const auto past = fs::last_write_time(home_ / ".freebsdx-theme") - std::chrono::hours(1);
    fs::last_write_time(home_ / ".local/share/freebsdx/desktop/theme", past);
    const auto told = appdata::moveOld();
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme"), "newer");
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme.bak"), "new");
    EXPECT_FALSE(fs::exists(home_ / ".freebsdx-theme"));
    ASSERT_EQ(told.size(), 1u);
    EXPECT_NE(told[0].find("theme.bak"), std::string::npos) << told[0];
}

TEST_F(AppData, AnOlderOldCopyIsKeptBesideAndNothingReplaced) {
    put(".freebsdx-theme", "old");
    put(".local/share/freebsdx/desktop/theme", "new");
    const auto past = fs::last_write_time(home_ / ".local/share/freebsdx/desktop/theme") - std::chrono::hours(1);
    fs::last_write_time(home_ / ".freebsdx-theme", past);
    put(".local/share/freebsdx/desktop/theme.left", "an earlier one");   // (not over it either)
    const auto told = appdata::moveOld();
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme"), "new");
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme.left"), "an earlier one");
    EXPECT_EQ(read(home_ / ".local/share/freebsdx/desktop/theme.left2"), "old");
    EXPECT_FALSE(fs::exists(home_ / ".freebsdx-theme"));
    EXPECT_EQ(told.size(), 1u);
}

TEST_F(AppData, FoldersAreMergedFileByFileAndTheSameIsJustRemoved) {
    // The Browser's: tabs newer in the old place, history the same, a file only there.
    const fs::path now = home_ / ".local/share/freebsdx/com.freebsdx.browser/browser";
    put(".local/share/freebsdx/com.freebsdx.browser/browser/session", "tabs");
    put(".local/share/freebsdx/com.freebsdx.browser/browser/history", "same");
    fs::last_write_time(now / "session", fs::last_write_time(now / "session") - std::chrono::hours(1));
    put(".freebsdx/browser/session", "more tabs");
    put(".freebsdx/browser/history", "same");
    put(".freebsdx/browser/only-here", "x");
    const auto told = appdata::moveOld();
    EXPECT_EQ(read(now / "session"), "more tabs");
    EXPECT_EQ(read(now / "session.bak"), "tabs");
    EXPECT_EQ(read(now / "history"), "same");
    EXPECT_FALSE(fs::exists(now / "history.bak"));
    EXPECT_FALSE(fs::exists(now / "history.left"));
    EXPECT_EQ(read(now / "only-here"), "x");
    EXPECT_FALSE(fs::exists(home_ / ".freebsdx"));               // (all of it settled: gone)
    EXPECT_EQ(told.size(), 1u);                                   // (only the tabs needed saying)
    EXPECT_TRUE(appdata::moveOld().empty());                     // (again: nothing to do)
}

TEST_F(AppData, AskingForOneMovesItsOldOneFirst) {
    put(".freebsdx/crashes/x.crash", "boom");
    put(".freebsdx/app-permissions", "p");
    const std::string crashes = appdata::desktop("crashes");     // (as the crash handler does, early)
    EXPECT_EQ(read(fs::path(crashes) / "x.crash"), "boom");
    EXPECT_TRUE(fs::exists(home_ / ".freebsdx/app-permissions")); // (only what was asked for)
    put(".freebsdx-weather", "Seoul");
    EXPECT_EQ(read(appdata::data("com.freebsdx.weather", "places")), "Seoul");
    put(".freebsdx/weather/abc", "report");
    EXPECT_EQ(read(fs::path(appdata::cache("com.freebsdx.weather", "reports")) / "abc"), "report");
}

}  // namespace
