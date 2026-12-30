// Manifests, evdev controllers, backup jobs, and the EQ's frequency response.

#include "xserver/bundle_install.h"
#include "xserver/desktop_parse.h"
#include "xserver/audio_eq.h"
#include <cmath>
#include <cstring>
#include <gtest/gtest.h>
#include <vector>

using namespace fbx::xserver;

TEST(Manifest, JsonStrings) {
    std::string_view m = R"({ "name": "Camera", "identifier": "com.freebsdx.camera",
                              "quote": "say \"hi\"", "n": 3 })";
    EXPECT_EQ(desktop::jsonString(m, "name"), "Camera");
    EXPECT_EQ(desktop::jsonString(m, "identifier"), "com.freebsdx.camera");
    EXPECT_EQ(desktop::jsonString(m, "quote"), "say \"hi\"");
    EXPECT_EQ(desktop::jsonString(m, "missing"), "");
}

// Real output from this laptop, plus a USB and a Bluetooth pad.
constexpr std::string_view kEvdev =
    "kern.evdev.input.7.uniq: \n"
    "kern.evdev.input.7.phys: hmt0\n"
    "kern.evdev.input.7.id: { bustype = 0x0018, vendor = 0x04f3, product = 0x309c, version = 0x0001 }\n"
    "kern.evdev.input.7.name: ELAN1200:01 04F3:309C TouchPad\n"
    "kern.evdev.input.5.name: Control Method Lid Switch\n"
    "kern.evdev.input.5.id: { bustype = 0x0019, vendor = 0x0000, product = 0x0000, version = 0x0001 }\n"
    "kern.evdev.input.9.name: Microsoft X-Box 360 pad\n"
    "kern.evdev.input.9.phys: usb-0000:00:14.0-2/input0\n"
    "kern.evdev.input.9.id: { bustype = 0x0003, vendor = 0x045e, product = 0x028e, version = 0x0110 }\n"
    "kern.evdev.input.10.name: Wireless Controller\n"
    "kern.evdev.input.10.uniq: a4:ae:12:00:11:22\n"
    "kern.evdev.input.10.id: { bustype = 0x0005, vendor = 0x054c, product = 0x09cc, version = 0x8100 }\n"
    "kern.evdev.input.11.name: Wireless Controller Touchpad\n"
    "kern.evdev.input.11.id: { bustype = 0x0005, vendor = 0x054c, product = 0x09cc, version = 0x8100 }\n"
    "kern.evdev.input.4.name: AT keyboard\n";

TEST(GameControllers, ParsesSysctlAndPicksPads) {
    auto devs = desktop::parseEvdevSysctl(kEvdev);
    ASSERT_EQ(devs.size(), 6u);
    EXPECT_EQ(devs[0].index, 4u);                      // index order
    const auto& tp = devs[2];
    EXPECT_EQ(tp.index, 7u);
    EXPECT_EQ(tp.vendor, 0x04f3u);
    EXPECT_EQ(tp.bustype, 0x18u);
    EXPECT_EQ(tp.phys, "hmt0");

    std::vector<std::string> pads;
    for (const auto& d : devs)
        if (desktop::isGameController(d)) pads.push_back(d.name);
    ASSERT_EQ(pads.size(), 2u);                         // not the touchpad, lid or keyboard
    EXPECT_EQ(pads[0], "Microsoft X-Box 360 pad");
    EXPECT_EQ(pads[1], "Wireless Controller");          // DualShock, not its touchpad
    EXPECT_EQ(devs[4].bustype, desktop::kBusBluetooth);
    EXPECT_NE(desktop::controllerId(devs[4]), desktop::controllerId(devs[5]));
}

TEST(Backup, JobsDefaultAndParse) {
    auto d = desktop::parseBackupJobs("", "/home/u");
    ASSERT_EQ(d.size(), 1u);
    EXPECT_EQ(d[0].source, "/home/u");
    EXPECT_EQ(d[0].destination, "/home/u/Backups");

    auto j = desktop::parseBackupJobs("# mine\nDocs\t~/Documents\t/mnt/usb/backups\n"
                                      "bad\trelative\t/x\nNoDest\t/a\n", "/home/u");
    ASSERT_EQ(j.size(), 1u);
    EXPECT_EQ(j[0].name, "Docs");
    EXPECT_EQ(j[0].source, "/home/u/Documents");
    EXPECT_EQ(desktop::jobId(j[0]).size(), 8u);
    EXPECT_EQ(desktop::slug("Home folder"), "home-folder");
    EXPECT_EQ(desktop::slug("  !!"), "backup");
    EXPECT_EQ(desktop::slug("내 문서 (2)"), "내-문서-2");
    // A folder written with a / at its end is the same folder, and still left out of its own copy.
    j = desktop::parseBackupJobs("All\t~/\t~/Backups/\nDisk\t/\t/mnt/usb//\n", "/home/u");
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(desktop::relativeInside(j[0].source, j[0].destination), "Backups");
    EXPECT_EQ(j[1].source, "/");
    EXPECT_EQ(j[1].destination, "/mnt/usb");
    EXPECT_EQ(desktop::relativeInside("/home/u", "/home/u/Backups"), "Backups");
    EXPECT_EQ(desktop::relativeInside("/home/u", "/home/user2"), "");
    EXPECT_EQ(desktop::relativeInside("/home/u", "/mnt/usb"), "");
}

// ── EQ ───────────────────────────────────────────────────────────────────────

namespace {
// Steady-state gain (dB) of the EQ at `hz`, measured with a sine.
double gainAt(const eq::Gains& g, double hz) {
    const double rate = 48000;
    eq::Equalizer e;
    e.configure(g, rate);
    const size_t n = 48000;
    std::vector<int32_t> buf(n * 2);
    for (size_t i = 0; i < n; ++i)
        buf[i * 2] = buf[i * 2 + 1] = static_cast<int32_t>(8000 * std::sin(2 * M_PI * hz * i / rate));
    e.process(buf.data(), n);
    double in = 0, out = 0;
    for (size_t i = n / 2; i < n; ++i) {                  // skip the transient
        double x = 8000 * std::sin(2 * M_PI * hz * i / rate);
        in += x * x;
        out += static_cast<double>(buf[i * 2]) * buf[i * 2];
    }
    return 10 * std::log10(out / in);
}
}  // namespace

TEST(AudioEq, FlatIsBitExact) {
    eq::Equalizer e;
    e.configure(eq::presetGains(eq::kFlat), 48000);
    EXPECT_TRUE(e.flat());
    std::vector<int32_t> buf{1, -2, 3000, -32768};
    e.process(buf.data(), 2);
    EXPECT_EQ(buf, (std::vector<int32_t>{1, -2, 3000, -32768}));
}

TEST(AudioEq, BandsHitTheirGainAtCenter) {
    EXPECT_NEAR(gainAt({0, 0, 6, 0, 0}, 1000), 6.0, 0.3);     // mid peak
    EXPECT_NEAR(gainAt({0, 0, -9, 0, 0}, 1000), -9.0, 0.3);
    EXPECT_NEAR(gainAt({0, 0, 6, 0, 0}, 10000), 0.0, 0.5);    // far from the mid band
    EXPECT_NEAR(gainAt({12, 0, 0, 0, 0}, 30), 12.0, 0.5);     // low shelf, well below 80 Hz
    EXPECT_NEAR(gainAt({0, 0, 0, 0, 6}, 18000), 6.0, 0.5);    // high shelf, well above 10 kHz
}

TEST(AudioEq, PresetsAndClamp) {
    EXPECT_EQ(eq::presetGains(eq::kBassBoost)[0], 6);
    EXPECT_EQ(eq::presetGains(99), eq::presetGains(eq::kFlat));
    auto g = eq::clampGains({40, -40, 0, 12, -12});
    EXPECT_EQ(g[0], 12);
    EXPECT_EQ(g[1], -12);
}

// ── Login items ──────────────────────────────────────────────────────────────

#include "shared/autostart.h"

TEST(LoginItems, AppEntryLaunchesByBundleId) {
    namespace as = fbx::shared::autostart;
    std::string text = as::appEntry("Notes", "/apps/Notes.xapp/bin/notes", "com.freebsdx.notes");
    as::Entry e;
    ASSERT_TRUE(as::parse(text, e));
    EXPECT_EQ(e.app_id, "com.freebsdx.notes");
    EXPECT_EQ(e.name, "Notes");
    EXPECT_TRUE(as::shouldLaunch(e));
    EXPECT_TRUE(as::isEntryFile(as::appEntryFile("com.freebsdx.notes")));
}

// ── Shortcut registry / old-cache rule ───────────────────────────────────────

#include "xserver/shortcuts.h"
#include "xserver/opt_storage_service.h"

TEST(Shortcuts, RegistryFitsTheWireAndToggles) {
    for (const auto& d : shortcuts::kAll) {
        EXPECT_LT(std::strlen(d.action), 48u) << d.action;
        EXPECT_LT(std::strlen(d.binding), 16u) << d.binding;
        EXPECT_EQ(shortcuts::byAction(d.action), d.id);
    }
    EXPECT_EQ(shortcuts::byAction("Mission Control"), shortcuts::kCount);   // not a real shortcut here
    shortcuts::g_disabled = 0;
    EXPECT_TRUE(shortcuts::enabled(shortcuts::kLock));
    shortcuts::setEnabled(shortcuts::kLock, false);
    EXPECT_FALSE(shortcuts::enabled(shortcuts::kLock));
    EXPECT_TRUE(shortcuts::enabled(shortcuts::kClose));
    shortcuts::setEnabled(shortcuts::kLock, true);
    EXPECT_EQ(shortcuts::g_disabled.load(), 0u);
}

TEST(OptStorage, StaleMeansUntouchedFor30Days) {
    const std::time_t now = 2'000'000'000, day = 86400;
    EXPECT_TRUE(OptStorageService::isStale(now - 31 * day, now - 31 * day, now));
    EXPECT_FALSE(OptStorageService::isStale(now - 31 * day, now - 2 * day, now));   // read recently
    EXPECT_FALSE(OptStorageService::isStale(now - 2 * day, now - 31 * day, now));   // written recently
}

// ── GEOM disks (com.freebsdx.Storage) ────────────────────────────────────────

#include "xserver/geom_parse.h"

TEST(Geom, DiskSummaryFromRealOutput) {
    EXPECT_EQ(geom::diskSummary(
        "Geom name: nda0\nProviders:\n1. Name: nda0\n   Mediasize: 256060514304 (238G)\n"
        "   Sectorsize: 512\n   descr: SAMSUNG MZVLW256HEHP-00000\n   ident: S35ENX0J\n\n"
        "Geom name: da0\nProviders:\n1. Name: da0\n   Mediasize: 15728640000 (15G)\n   descr: USB Stick\n"),
        "nda0 (238G SAMSUNG MZVLW256HEHP-00000),da0 (15G USB Stick)");
    EXPECT_EQ(geom::diskSummary(""), "");
}

// ── App time limits / security keys ──────────────────────────────────────────

#include "xserver/applimit_parse.h"
#include "xserver/usb_list.h"

TEST(AppLimit, UsageResetsOnANewDayAndNotifiesOnce) {
    EXPECT_EQ(applimit::parseUsage("2026-10-29|com.a=600;com.b=60", "2026-10-29").at("com.a"), 600u);
    EXPECT_TRUE(applimit::parseUsage("2026-10-28|com.a=600", "2026-10-29").empty());   // yesterday
    auto u = applimit::parseUsage(applimit::formatUsage("D", {{"x", 5}, {"y", 9}}), "D");
    EXPECT_EQ(u.size(), 2u);
    auto told = applimit::parseNotified("D|com.a;com.b", "D");
    EXPECT_EQ(told.size(), 2u);
    EXPECT_TRUE(applimit::parseNotified("C|com.a", "D").empty());
    EXPECT_EQ(applimit::parseNotified(applimit::formatNotified("D", told), "D"), told);
    EXPECT_TRUE(applimit::over(600, 10));                // 10 min = 600 s
    EXPECT_FALSE(applimit::over(599, 10));
    EXPECT_TRUE(applimit::over(6000, 10));               // set below what's used already
    EXPECT_FALSE(applimit::over(20, 0));                 // no limit
    EXPECT_EQ(applimit::parseMap("a=1;bad;b=x;c=;=3;d=4294967296;e=7").size(), 2u);
    EXPECT_EQ(applimit::dayKey(0).size(), 10u);
}

TEST(SecurityKeys, RecognisedByVendor) {
    fbx::xserver::usb::UsbInfo yubi; yubi.vid = 0x1050; yubi.pid = 0x0407;
    fbx::xserver::usb::UsbInfo titan; titan.vid = 0x18d1; titan.pid = 0x5026;
    fbx::xserver::usb::UsbInfo pixel; pixel.vid = 0x18d1; pixel.pid = 0x4ee1;   // a Google phone
    fbx::xserver::usb::UsbInfo stick; stick.vid = 0x0781; stick.pid = 0x5567;
    EXPECT_TRUE(fbx::xserver::usb::isSecurityKey(yubi));
    EXPECT_TRUE(fbx::xserver::usb::isSecurityKey(titan));
    EXPECT_FALSE(fbx::xserver::usb::isSecurityKey(pixel));
    EXPECT_FALSE(fbx::xserver::usb::isSecurityKey(stick));
}

// ── Hotspot capability / Syncthing ───────────────────────────────────────────

#include "xserver/extras_parse.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

TEST(Extras, SyncthingConfigAndStatus) {
    constexpr std::string_view kXml =
        "<configuration version=\"37\">\n"
        "  <folder id=\"abcd-1234\" label=\"Documents\" path=\"/home/u/Documents\" type=\"sendreceive\">\n"
        "    <paused>false</paused>\n  </folder>\n"
        "  <folder id=\"photos\" label=\"\" path=\"/home/u/Photos\" paused=\"true\">\n  </folder>\n"
        "  <gui enabled=\"true\"><address>127.0.0.1:8384</address><apikey>Xy12-ab_C</apikey></gui>\n"
        "</configuration>\n";
    auto f = extras::parseFolders(kXml);
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0].label, "Documents");
    EXPECT_FALSE(f[0].paused);
    EXPECT_EQ(f[1].label, "photos");                 // empty label → id
    EXPECT_TRUE(f[1].paused);
    EXPECT_EQ(extras::parseApiKey(kXml), "Xy12-ab_C");

    uint32_t state = 9, progress = 9;
    extras::folderState(R"({"globalBytes": 1000, "needBytes": 250, "state": "syncing"})", false, state, progress);
    EXPECT_EQ(state, 1u);
    EXPECT_EQ(progress, 75u);
    extras::folderState(R"({"globalBytes":1000,"needBytes":0,"state":"idle"})", false, state, progress);
    EXPECT_EQ(state, 0u);
    EXPECT_EQ(progress, 100u);
    extras::folderState("", false, state, progress);                 // API unreachable
    EXPECT_EQ(state, 3u);
    extras::folderState("", true, state, progress);
    EXPECT_EQ(state, 2u);
    EXPECT_TRUE(extras::safeFolderId("abcd-1234"));
    EXPECT_FALSE(extras::safeFolderId("a/../b"));
    EXPECT_FALSE(extras::safeFolderId("x;rm"));
}

// ── Installing a bundle ─────────────────────────────────────────────────────

namespace {

struct Install : ::testing::Test {
    std::filesystem::path home, apps, from;
    void SetUp() override {
        char dir[] = "/tmp/bundle-XXXXXX";
        ASSERT_NE(::mkdtemp(dir), nullptr);
        home = dir;
        apps = home / "apps";
        from = home / "new" / "Paint.xapp";
        bundle(from, "org.example.paint", "two");
    }
    void TearDown() override {
        ASSERT_TRUE(home.string().starts_with("/tmp/bundle-"));
        for (const auto& e : std::filesystem::recursive_directory_iterator(home))
            if (e.is_regular_file() && !e.is_symlink()) std::filesystem::permissions(e.path(), std::filesystem::perms::owner_all);
        std::filesystem::remove_all(home);
    }
    static void put(const std::filesystem::path& at, const std::string& text) {
        std::filesystem::create_directories(at.parent_path());
        std::ofstream(at) << text;
    }
    static std::string text(const std::filesystem::path& at) {
        std::stringstream s;
        s << std::ifstream(at).rdbuf();
        return s.str();
    }
    static void bundle(const std::filesystem::path& at, const std::string& id, const std::string& version) {
        put(at / "manifest.json", id);
        put(at / "bin/paint", version);
    }
    std::string install() {
        return fbx::xserver::installBundle(from, apps, "org.example.paint",
                                           [](const std::filesystem::path& p) { return text(p / "manifest.json"); });
    }
    [[nodiscard]] size_t inApps() const {
        return static_cast<size_t>(std::distance(std::filesystem::directory_iterator(apps), std::filesystem::directory_iterator()));
    }
};

}  // namespace

TEST_F(Install, NewAndThenAgain) {
    EXPECT_EQ(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "two");
    put(apps / "Paint.xapp/old-file", "of the last version");
    put(from / "bin/paint", "three");
    EXPECT_EQ(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "three");
    EXPECT_FALSE(std::filesystem::exists(apps / "Paint.xapp/old-file"));
    EXPECT_EQ(inApps(), 1u) << "nothing of it is left beside it";
}

TEST_F(Install, WhatWasThereStaysIfTheNewOneCannotBeCopied) {
    if (::geteuid() == 0) GTEST_SKIP() << "root reads it all";
    bundle(apps / "Paint.xapp", "org.example.paint", "one");
    std::filesystem::permissions(from / "bin/paint", std::filesystem::perms::none);
    EXPECT_TRUE(install().starts_with("Copy failed")) << install();
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "one");
    EXPECT_EQ(inApps(), 1u);
}

TEST_F(Install, NoLinksOutOfIt) {
    put(home / "secret", "a private key");
    std::filesystem::create_symlink(home / "secret", from / "readme.txt");
    EXPECT_NE(install(), "");
    EXPECT_FALSE(std::filesystem::exists(apps / "Paint.xapp"));
}

TEST_F(Install, NotOverAnotherApp) {
    bundle(apps / "Paint.xapp", "com.other.paint", "theirs");
    EXPECT_NE(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "theirs");
}

TEST_F(Install, NotOverItsSourceNorItself) {
    bundle(apps / "Paint.xapp", "org.example.paint", "one");
    put(apps / "Paint.xapp/.git/HEAD", "x");
    EXPECT_NE(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "one");
    from = apps / "Paint.xapp";
    std::filesystem::remove_all(from / ".git");
    EXPECT_EQ(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "one") << "installed from where it is: it was deleted first, and then wasn't there to copy";
}

TEST_F(Install, BrokenOffTheLastTime) {
    bundle(apps / ".Paint.xapp.old", "org.example.paint", "one");
    put(apps / ".Paint.xapp.new/bin/half", "");
    EXPECT_EQ(install(), "");
    EXPECT_EQ(text(apps / "Paint.xapp/bin/paint"), "two");
    EXPECT_EQ(inApps(), 1u);
}
