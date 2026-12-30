// What apps remember: the store (app_settings.h) and where windows open (window_place.h).
#include "xserver/app_settings.h"
#include "xserver/ipc_socket.h"
#include "xserver/safe_store.h"
#include "xserver/toggle_store.h"
#include "xserver/window_place.h"
#include <gtest/gtest.h>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx;
using namespace fbx::xserver;
namespace fs = std::filesystem;

// Which app a connection is, here: decided by the test.
static std::string g_app;
namespace fbx::xserver {
std::string verifiedAppId(int) noexcept { return g_app; }
}

namespace {

struct Dir {
    std::string path;
    Dir() {
        char t[] = "/tmp/fbx-app-settings-XXXXXX";
        path = ::mkdtemp(t);
    }
    ~Dir() { std::error_code ec; fs::remove_all(path, ec); }
};

}  // namespace

TEST(AppSettingsStore, KeepsEachAppsOwnAcrossStarts) {
    Dir d;
    const std::string dir = d.path + "/kept";
    {
        AppSettingsStore s(dir);
        EXPECT_FALSE(s.get("com.a", "zoom"));
        EXPECT_TRUE(s.set("com.a", "zoom", "125"));
        EXPECT_TRUE(s.set("com.a", "name", "a = b = c, 한글"));
        EXPECT_FALSE(s.get("com.b", "zoom"));
    }
    ASSERT_TRUE(safestore::flush(5000));
    AppSettingsStore s(dir);
    EXPECT_EQ("125", s.get("com.a", "zoom"));
    EXPECT_EQ("a = b = c, 한글", s.get("com.a", "name"));
    struct stat st{};
    ASSERT_EQ(0, ::stat(dir.c_str(), &st));
    EXPECT_EQ(0700u, st.st_mode & 0777u);
    EXPECT_TRUE(s.set("com.a", "zoom", ""));                  // removed
    EXPECT_FALSE(s.get("com.a", "zoom"));
    EXPECT_TRUE(s.set("com.a", "name", ""));                  // and with the last, the file
    ASSERT_TRUE(safestore::flush(5000));
    EXPECT_FALSE(fs::exists(dir + "/com.a"));
    fs::remove_all(dir);                                      // its folder gone: the first is lost, then it's made anew
    EXPECT_TRUE(s.set("com.a", "zoom", "1"));
    ASSERT_TRUE(safestore::flush(5000));
    EXPECT_TRUE(s.set("com.a", "zoom", "2"));
    ASSERT_TRUE(safestore::flush(5000));
    EXPECT_EQ("2", AppSettingsStore(dir).get("com.a", "zoom"));
}

TEST(AppSettingsStore, RefusesWhatCouldReachOutsideItsFile) {
    Dir d;
    AppSettingsStore s(d.path + "/kept");
    for (const char* app : {"", ".", "..", "../x", "a/b", ".new", "a\nb"}) EXPECT_FALSE(s.set(app, "zoom", "1")) << app;
    for (const char* name : {"", "a=b", "a\nb", "A", "a b", "12345678901234567890123456789012"}) EXPECT_FALSE(s.set("com.a", name, "1")) << name;
    EXPECT_FALSE(s.set("com.a", "zoom", "1\n@window=0 0 1 1 0"));
    EXPECT_FALSE(s.set("com.a", "zoom", std::string(216, 'x')));
    EXPECT_TRUE(s.set("com.a", "zoom", std::string(215, 'x')));
    EXPECT_FALSE(fs::exists(d.path + "/x"));
}

TEST(AppSettingsStore, HoldsOnlySoMany) {
    Dir d;
    AppSettingsStore s(d.path + "/kept");
    for (size_t i = 0; i < shared::kMaxAppSettings; ++i) EXPECT_TRUE(s.set("com.a", "n" + std::to_string(i), "1"));
    EXPECT_FALSE(s.set("com.a", "more", "1"));
    EXPECT_TRUE(s.set("com.a", "n0", "2"));
    EXPECT_TRUE(s.set("com.a", "@window", "1 2 300 400 0"));  // (the compositor's own always fits)
    ASSERT_TRUE(safestore::flush(5000));
    AppSettingsStore again(d.path + "/kept");
    EXPECT_EQ("1 2 300 400 0", again.get("com.a", "@window"));
    EXPECT_EQ("2", again.get("com.a", "n0"));
}

TEST(AppSettingsStore, AHandEditedFileDoesNoHarm) {
    Dir d;
    fs::create_directories(d.path + "/kept");
    std::ofstream(d.path + "/kept/com.a") << "no equals sign\n=x\nBAD=1\nzoom=110\n\n@window=junk\nlong=" << std::string(5000, 'y') << "\n";
    AppSettingsStore s(d.path + "/kept");
    EXPECT_EQ("110", s.get("com.a", "zoom"));
    EXPECT_FALSE(s.get("com.a", "long"));
    EXPECT_FALSE(place::parse(*s.get("com.a", "@window")));
}

TEST(AppSettingsStore, ResetAndRemovingAnApp) {
    Dir d;
    AppSettingsStore s(d.path + "/kept");
    s.set("com.a", "zoom", "1");
    s.set("com.b", "zoom", "2");
    EXPECT_EQ(2u, s.reset());
    EXPECT_EQ(0u, s.reset());
    EXPECT_FALSE(s.get("com.a", "zoom"));
    EXPECT_TRUE(s.set("com.a", "zoom", "3"));                 // apps go on as before
    s.forget("com.a");
    EXPECT_FALSE(s.get("com.a", "zoom"));
    EXPECT_FALSE(s.set("com.a", "zoom", "4"));                // removed, though still running
    ASSERT_TRUE(safestore::flush(5000));
    EXPECT_FALSE(fs::exists(d.path + "/kept/com.a"));
    s.back("com.a");
    EXPECT_TRUE(s.set("com.a", "zoom", "5"));
}

TEST(AppSettingsService, AnAppReachesOnlyItsOwn) {
    Dir d;
    ::setenv("HOME", d.path.c_str(), 1);                      // (the store's folder is settled once)
    auto ask = [](shared::AppSettingsOpcode op, const char* name, const char* value) {
        int sv[2];
        EXPECT_EQ(0, ::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
        auto client = std::make_shared<IpcSocket>(UniqueFd(sv[0]));
        IpcSocket peer{UniqueFd(sv[1])};
        shared::XBusMessage m{};
        m.magic_ = shared::XBUS_MAGIC;
        m.transaction_id_ = 7;
        m.opcode_ = static_cast<uint32_t>(op);
        shared::AppSetting a{};
        std::strncpy(a.name_, name, sizeof(a.name_));         // (may fill it: no end)
        std::strncpy(a.value_, value, sizeof(a.value_));
        std::memcpy(m.payload_, &a, sizeof(a));
        AppSettingsService::handleMessage(m, client);
        auto got = peer.receiveMessage();
        shared::AppSetting rep{};
        EXPECT_TRUE(got.has_value());
        if (!got) return rep;
        const auto* r = reinterpret_cast<const shared::XBusMessage*>(got->first.data());
        EXPECT_EQ(7u, r->transaction_id_);
        std::memcpy(&rep, r->payload_, sizeof(rep));
        return rep;
    };
    using O = shared::AppSettingsOpcode;
    g_app = "com.a";
    EXPECT_EQ(1u, ask(O::Set, "zoom", "150").found_);
    EXPECT_STREQ("150", ask(O::Get, "zoom", "").value_);
    g_app = "com.b";
    EXPECT_EQ(0u, ask(O::Get, "zoom", "").found_);
    g_app = "";                                               // a program that's no installed app
    EXPECT_EQ(0u, ask(O::Set, "zoom", "1").found_);
    EXPECT_EQ(0u, ask(O::Get, "zoom", "").found_);
    g_app = "com.a";
    AppSettingsService::store().set("com.a", "@window", "1 2 300 400 0");
    EXPECT_EQ(0u, ask(O::Get, "@window", "").found_);         // the compositor's own
    EXPECT_EQ(0u, ask(O::Set, "@window", "0 0 9 9 0").found_);
    EXPECT_EQ(0u, ask(O::Set, std::string(32, 'a').c_str(), std::string(216, 'b').c_str()).found_);
    EXPECT_EQ("1 2 300 400 0", AppSettingsService::store().get("com.a", "@window"));
}

// ── Where a window opens ─────────────────────────────────────────────────────

TEST(WindowPlace, ReadsBackWhatItWrote) {
    const place::Place p{-12, 40, 900, 600, true};
    EXPECT_EQ(p, place::parse(place::format(p)));
    for (const char* bad : {"", "1 2 3", "1 2 3 4", "1 2 0 4 0", "1 2 3 -4 0", "1 2 3 4 0 5", "a b c d e", "1 2 99999 4 0", "nan 1 2 3 0"})
        EXPECT_FALSE(place::parse(bad)) << bad;
}

TEST(WindowPlace, MovesBackIntoView) {
    const place::Screen s{0, 1280, 720};
    EXPECT_EQ((place::Place{100, 100, 600, 400}), place::fit({100, 100, 600, 400}, s));
    EXPECT_EQ((place::Place{680, 320, 600, 400}), place::fit({3000, 3000, 600, 400}, s));
    EXPECT_EQ((place::Place{0, 28, 600, 400}), place::fit({-500, -500, 600, 400}, s));
    EXPECT_EQ((place::Place{0, 28, 1280, 692}), place::fit({10, 60, 2400, 1300}, s));
    EXPECT_EQ((place::Place{0, 28, 240, 160}), place::fit({0, 28, 1, 1}, s));
}

TEST(WindowPlace, BesideOneAlreadyThere) {
    const place::Screen s{0, 1280, 720};
    const place::Place p{100, 100, 600, 400};
    EXPECT_EQ(p, place::beside(p, {}, s));
    EXPECT_EQ(p, place::beside(p, {{300, 100, 600, 400}}, s));
    EXPECT_EQ((place::Place{130, 130, 600, 400}), place::beside(p, {p}, s));
    std::vector<place::Place> open;
    for (int i = 0; i < 12; ++i) {                            // always in view, never over another
        const auto q = place::beside(p, open, s);
        EXPECT_EQ(q, place::fit(q, s));
        for (const auto& o : open) EXPECT_FALSE(o.x == q.x && o.y == q.y) << i;
        open.push_back(q);
    }
    const place::Place full{0, 28, 1280, 692};                // nowhere to go
    EXPECT_EQ(full, place::beside(full, {full}, s));
}

// (Written in place, a full disk left it empty: read as off at the next start. Here no file
// may grow, which fails a write the same way.)
TEST(ToggleStore, AFullDiskLeavesWhatWasKept) {
    Dir d;
    const char* was = std::getenv("HOME");
    const std::string home = was ? was : "";
    const char* xdg = std::getenv("XDG_DATA_HOME");
    const std::string data = xdg ? xdg : "";
    ::setenv("HOME", d.path.c_str(), 1);
    ::unsetenv("XDG_DATA_HOME");
    const uint32_t on[2] = {1, 7}, off[2] = {0, 0};
    EXPECT_TRUE(toggle::saveInts("test-toggle", on, 2));

    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    rlimit before{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &before), 0);
    rlimit none = before;
    none.rlim_cur = 0;
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &none), 0);
    const bool said = toggle::saveInts("test-toggle", off, 2);
    ::setrlimit(RLIMIT_FSIZE, &before);
    std::signal(SIGXFSZ, handler);

    EXPECT_FALSE(said);
    uint32_t now[2] = {5, 5};
    toggle::loadInts("test-toggle", now, 2);
    EXPECT_EQ(now[0], 1u);
    EXPECT_EQ(now[1], 7u);
    EXPECT_TRUE(toggle::saveInts("test-toggle", off, 2));
    toggle::loadInts("test-toggle", now, 2);
    EXPECT_EQ(now[0], 0u);

    if (was) ::setenv("HOME", home.c_str(), 1); else ::unsetenv("HOME");
    if (xdg) ::setenv("XDG_DATA_HOME", data.c_str(), 1);
}
