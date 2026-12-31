// A monitor plugged in and pulled out while the desktop runs: the compositor's
// DrmDevice on xdrm_intel, driving a simulated chip (kernel/xdrm/tests/xi_sim.c).
#include <gtest/gtest.h>
#include <thread>
#include <chrono>

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>
#include <set>
#include <vector>

#include "xdrm_test.h"
#include "../drivers/intel/xi_vbt.h"
#include "xi_sim.h"
#include "xserver/drm_device.h"
#include "xserver/edid_name.h"
#include "xserver/lid_state.h"
#include "xserver/seat_manager.h"

namespace {
int g_fd = -1;
std::set<void*>& mapped() { static std::set<void*> s; return s; }
}

// libdrm's ioctl()/read() reach xdrm through its harness; mmap() of the device here.
extern "C" void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (fd >= 0 && fd == g_fd) {
        void* p = xdrm_test_mmap(fd, static_cast<uint64_t>(off), len);
        if (!p) { errno = EACCES; return MAP_FAILED; }
        mapped().insert(p);
        return p;
    }
    using Fn = void* (*)(void*, size_t, int, int, int, off_t);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "mmap"));
    return real(addr, len, prot, flags, fd, off);
}
extern "C" int munmap(void* p, size_t len) {
    if (g_fd >= 0 && mapped().erase(p)) return 0;
    using Fn = int (*)(void*, size_t);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "munmap"));
    return real(p, len);
}

namespace fbx::xserver {
namespace {

struct TestSeat : ISeatManager {
    std::expected<SeatDevice, std::error_code> openDevice(const std::string&) noexcept override {
        g_fd = xdrm_test_open();
        return SeatDevice{UniqueFd(g_fd), 1};
    }
    std::expected<void, std::error_code> closeDevice(int) noexcept override {
        xdrm_test_close(g_fd);
        g_fd = -1;
        return {};
    }
    int getFd() const noexcept override { return -1; }
    std::expected<void, std::error_code> dispatch(int) noexcept override { return {}; }
};

// 1920x1080 at 60 Hz, and 640x480: the simulated laptop's size.
std::vector<uint8_t> monitor() {
    std::vector<uint8_t> e(128);
    const uint8_t head[] = {0, 255, 255, 255, 255, 255, 255, 0, 0x04, 0x72};
    const uint8_t mode[] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0x0f, 0x28, 0x21, 0, 0, 0x1e};
    std::memcpy(e.data(), head, sizeof(head));
    std::memcpy(&e[54], mode, sizeof(mode));
    const uint8_t small[] = {0xd8, 0x09, 0x80, 0xa0, 0x20, 0xe0, 0x2d, 0x10, 0x10, 0x60, 0xa2, 0, 0x0f, 0x28, 0x21, 0, 0, 0x18};
    const uint8_t name[] = {0, 0, 0, 0xfc, 0, 'T', 'e', 's', 't', ' ', 'T', 'V', 0x0a, ' ', ' ', ' ', ' ', ' '};
    std::memcpy(&e[72], small, sizeof(small));
    std::memcpy(&e[90], name, sizeof(name));
    uint8_t sum = 0;
    for (uint8_t b : e) sum = static_cast<uint8_t>(sum + b);
    e[127] = static_cast<uint8_t>(-sum);
    return e;
}

// The same with a television's extension block (CEA-861), and named so.
std::vector<uint8_t> withExtension(std::vector<uint8_t> e, const char* name) {
    e.resize(256);
    std::memset(&e[95], ' ', 13);
    std::memcpy(&e[95], name, std::strlen(name));
    e[95 + std::strlen(name)] = 0x0a;
    e[126] = 1;
    e[128] = 0x02, e[129] = 3, e[130] = 4;
    for (const int block : {0, 128}) {
        uint8_t sum = 0;
        for (int i = block; i < block + 127; ++i) sum = static_cast<uint8_t>(sum + e[i]);
        e[block + 127] = static_cast<uint8_t>(-sum);
    }
    return e;
}

TEST(Television, ToldByItsNameAndItsExtension) {
    EXPECT_TRUE(isTelevision(withExtension(monitor(), "LG TV SSCR2")));
    EXPECT_TRUE(isTelevision(withExtension(monitor(), "LG TV")));
    EXPECT_TRUE(isTelevision(withExtension(monitor(), "Philips FTV")));
    EXPECT_TRUE(isTelevision(withExtension(monitor(), "SAMSUNG")));
    EXPECT_FALSE(isTelevision(withExtension(monitor(), "DELL U2720Q")));
    EXPECT_FALSE(isTelevision(withExtension(monitor(), "TVLOGIC 24")));   // (a word that starts with TV)
    EXPECT_FALSE(isTelevision(withExtension(monitor(), "SAMSUNG C27")));
    EXPECT_FALSE(isTelevision(monitor()));                                  // "Test TV", but no extension
}

class TwoMonitors : public ::testing::Test {
protected:
    TestSeat seat;
    std::unique_ptr<DrmDevice> drm;
    std::vector<uint8_t> tv = monitor();
    xi_vbt vbt{};
    bool pending[2]{};

    void SetUp() override {
        if (access("/dev/dri/card0", F_OK) != 0) GTEST_SKIP() << "DrmDevice looks for /dev/dri";
        sim_reset();
        vbt.version = 212;
        vbt.nports = 2;
        vbt.port[0].ddi = 'A', vbt.port[0].panel = true;
        vbt.port[1].ddi = 'B', vbt.port[1].hdmi = true, vbt.port[1].ddc_pin = 5;
        sim_set_ports(&vbt);
    }
    void start() {
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why)) << (why ? why : "");
        auto r = DrmDevice::create(seat);
        ASSERT_TRUE(r);
        drm = std::move(*r);
        ASSERT_TRUE(drm->discoverResources());
        drm->setCopyScanout(true);
        ASSERT_TRUE(drm->forceEnableDisplay());
    }
    // As main.cc does when it's told.
    void plugged(bool in) {
        sim_plug('B', in ? tv.data() : nullptr, in ? tv.size() : 0, SIM_MON_OK);
        const unsigned told = xdrm_test_hotplugs();
        for (int look = 0; look < (in ? 1 : 2); look++) {   // (gone on two looks, not one)
            xdrm_test_advance(2'100'000'000);
            xdrm_test_work();
        }
        ASSERT_EQ(told + 1, xdrm_test_hotplugs());
        ASSERT_TRUE(drm->rescan());
        ASSERT_TRUE(drm->forceEnableDisplay());
    }
    bool show(size_t output, uint32_t colour) {
        const auto& m = drm->outputs()[output].mode;
        const std::vector<uint32_t> px(size_t{m.width_} * m.height_, colour);
        pending[output] = true;
        const bool ok = drm->presentPixels(output, reinterpret_cast<const uint8_t*>(px.data()), m.width_ * 4, &pending[output]).has_value();
        xdrm_test_advance(34'000'000);
        if (ok) drm->handleEvent();   // (it waits for one)
        return ok && !pending[output];
    }
    void TearDown() override {
        drm.reset();
        xdrm_test_destroy_device();
        // (Screens are switched off on threads that aren't waited for, each with the device open
        // once more: what they hold is given back when they're done, a moment after this.)
        for (int i = 0; i < 3000 && xdrm_test_allocations() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_EQ(0, xdrm_test_allocations()) << "leaked buffers";
        EXPECT_TRUE(mapped().empty()) << "leaked mappings";
        EXPECT_EQ(0u, sim_bad_writes());
    }
};

TEST_F(TwoMonitors, OneThereFromTheStart) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_EQ(1920u, drm->outputs()[1].mode.width_);
    EXPECT_TRUE(show(0, 0x111111));
    EXPECT_TRUE(show(1, 0x222222));
    EXPECT_EQ(0x111111u, sim_pixel(5, 5));
    EXPECT_EQ(0x222222u, sim_two_pixel(5, 5));
}

TEST_F(TwoMonitors, PluggedInPulledOutAndInAgain) {
    start();
    ASSERT_EQ(1u, drm->outputs().size());
    EXPECT_TRUE(show(0, 0x111111));
    for (unsigned i = 1; i < 4; ++i) {
        plugged(true);
        ASSERT_EQ(2u, drm->outputs().size());
        EXPECT_TRUE(show(1, i));
        EXPECT_TRUE(show(0, 0x111100 + i));
        EXPECT_EQ(i, sim_two_pixel(1919, 1079));
        EXPECT_EQ(0x111100 + i, sim_pixel(5, 5));
        plugged(false);
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_FALSE(sim_two_lit()) << "dark once it's gone";
        EXPECT_TRUE(show(0, 0x333333));
        EXPECT_EQ(0x333333u, sim_pixel(5, 5));
    }
    EXPECT_EQ(3u, sim_two_times());
}

TEST_F(TwoMonitors, OneThatComesBackIsKnown) {
    start();
    const uint64_t panel = drm->monitorKey(0);
    EXPECT_NE(0u, panel);
    plugged(true);
    const uint64_t first = drm->monitorKey(1);
    EXPECT_NE(panel, first);
    EXPECT_EQ(panel, drm->monitorKey(0));
    plugged(false);
    plugged(true);
    EXPECT_EQ(first, drm->monitorKey(1));
    plugged(false);
    tv[12] ^= 1;                        // another of the same make: its serial number
    tv[127] = static_cast<uint8_t>(tv[127] + (tv[12] & 1 ? -1 : 1));
    plugged(true);
    EXPECT_NE(first, drm->monitorKey(1));
}

TEST_F(TwoMonitors, TheLidShutWithAMonitorThere) {
    sim_set_panel_off(true);
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_TRUE(drm->hasMonitor());
    EXPECT_TRUE(show(0, 0x111111));
    EXPECT_TRUE(show(1, 0x222222));
    for (int i = 0; i < 2; ++i) {
        drm->usePanel(false);
        ASSERT_TRUE(drm->rescan());
        ASSERT_TRUE(drm->forceEnableDisplay());
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_TRUE(show(0, 0x444444));
        xdrm_test_advance(1'000'000'000);
        EXPECT_EQ(0x444444u, sim_two_pixel(5, 5));
        EXPECT_EQ(0u, sim_light()) << "the laptop's screen is dark";
        EXPECT_EQ(1u, sim_two_times()) << "the monitor stayed lit all along";
        drm->usePanel(true);
        ASSERT_TRUE(drm->rescan());
        ASSERT_TRUE(drm->forceEnableDisplay());
        ASSERT_EQ(2u, drm->outputs().size());
        EXPECT_TRUE(show(0, 0x555555));
        EXPECT_TRUE(show(1, 0x666666));
        xdrm_test_advance(1'000'000'000);
        EXPECT_EQ(0x555555u, sim_pixel(5, 5));
        EXPECT_EQ(0x666666u, sim_two_pixel(5, 5));
        EXPECT_GT(sim_light(), 0u);
    }
}

// Then the laptop's own screen is all there is, lid or no lid.
TEST_F(TwoMonitors, TheMonitorPulledOutWithTheLidShut) {
    sim_set_panel_off(true);
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    drm->usePanel(false);
    ASSERT_TRUE(drm->rescan());
    ASSERT_TRUE(drm->forceEnableDisplay());
    EXPECT_TRUE(show(0, 0x444444));
    plugged(false);
    EXPECT_FALSE(drm->hasMonitor());
    ASSERT_EQ(1u, drm->outputs().size());
    EXPECT_TRUE(show(0, 0x777777));
    EXPECT_EQ(0x777777u, sim_pixel(5, 5));
    EXPECT_FALSE(sim_two_lit());
}

// The screen gone dark: a monitor is switched off, a television kept on, black
// (switched off, many switch themselves off and only their remote wakes them).
TEST_F(TwoMonitors, ATelevisionIsKeptOnWhenTheScreenGoesDark) {
    tv = withExtension(tv, "LG TV");
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_TRUE(drm->isTelevision(drm->outputs()[1].connector_id));
    EXPECT_FALSE(drm->isTelevision(drm->outputs()[0].connector_id));
    EXPECT_TRUE(show(1, 0));
    EXPECT_TRUE(drm->setDpms(false));
    EXPECT_TRUE(sim_two_lit());
    EXPECT_EQ(0u, sim_two_pixel(5, 5));
    EXPECT_TRUE(drm->setDpms(true));
    EXPECT_TRUE(show(1, 0x333333));
    EXPECT_EQ(0x333333u, sim_two_pixel(5, 5));
}

TEST_F(TwoMonitors, AMonitorIsSwitchedOffWhenTheScreenGoesDark) {
    tv = withExtension(tv, "DELL U2720Q");
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_FALSE(drm->isTelevision(drm->outputs()[1].connector_id));
    EXPECT_TRUE(drm->setDpms(false));
    EXPECT_FALSE(sim_two_lit());
    EXPECT_TRUE(drm->setDpms(true));
    EXPECT_TRUE(sim_two_lit());
}

// The same, not waited for; and turned on as it goes off, on is how it ends.
TEST_F(TwoMonitors, GoingDarkIsNotWaitedFor) {
    const auto until = [&](bool lit) {
        for (int i = 0; i < 3000 && sim_two_lit() != lit; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return sim_two_lit() == lit;
    };
    tv = withExtension(tv, "DELL U2720Q");
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    drm->displaysOff();
    EXPECT_TRUE(until(false));
    EXPECT_TRUE(drm->setDpms(true));
    EXPECT_TRUE(sim_two_lit());
    for (int i = 0; i < 20; ++i) {
        drm->displaysOff();
        EXPECT_TRUE(drm->setDpms(true));
        EXPECT_TRUE(sim_two_lit());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(sim_two_lit());
}

TEST_F(TwoMonitors, ATelevisionIsKeptOnWhenThatIsNotWaitedFor) {
    tv = withExtension(tv, "LG TV");
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_TRUE(show(1, 0));
    drm->displaysOff();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_TRUE(sim_two_lit());
    EXPECT_EQ(0u, sim_two_pixel(5, 5));
    EXPECT_TRUE(drm->setDpms(true));
}

// The next desktop starts the pointer where this one left it: what the pointer
// plane says, on the screen it's on.
TEST_F(TwoMonitors, WhereThePointerWasLeftIsRead) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_FALSE(drm->handedPointer()) << "no pointer yet";
    ASSERT_TRUE(drm->initCursor());
    // As the desktop does: on both, the laptop's off its right edge.
    drm->moveCursor(0, 1920 + 300, 200);
    drm->moveCursor(1, 300, 200);
    const auto at = drm->handedPointer();
    ASSERT_TRUE(at);
    EXPECT_EQ(1u, at->output);
    EXPECT_EQ(298, at->x) << "the picture's corner, 2 pixels before the arrow's tip";
    EXPECT_EQ(198, at->y);
}

// A mode chosen for the monitor (Settings > Display) is the one it's lit at, from then on.
TEST_F(TwoMonitors, TheMonitorAtTheModeChosenForIt) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    const auto modes = drm->monitorModes();
    ASSERT_GE(modes.size(), 2u);
    for (size_t i = 1; i < modes.size(); ++i) {
        const auto a = uint64_t{modes[i - 1].width} * modes[i - 1].height, b = uint64_t{modes[i].width} * modes[i].height;
        EXPECT_TRUE(a > b || (a == b && modes[i - 1].hz > modes[i].hz)) << "largest first, fastest first";
    }
    const auto pref = drm->monitorPreferred();
    EXPECT_EQ(1920u, pref.width);
    // Another one than it prefers, chosen for this monitor (by its key) only.
    const auto other = *std::ranges::find_if(modes, [&](const auto& m) { return m.width != pref.width || m.hz != pref.hz; });
    const uint64_t key = drm->monitor().key;
    drm->setModeChooser([&](uint64_t k) -> std::optional<refresh::Mode> { return k == key ? std::optional{other} : std::nullopt; });
    ASSERT_TRUE(drm->rescan());
    ASSERT_TRUE(drm->forceEnableDisplay());
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_EQ(other.width, drm->outputs()[1].mode.width_);
    EXPECT_EQ(other.height, drm->outputs()[1].mode.height_);
    EXPECT_EQ(other.hz, drm->outputs()[1].mode.refresh_rate_);
    EXPECT_EQ(other.width, drm->monitor().width) << "the size Settings shows";
    EXPECT_TRUE(show(1, 0x444444));
    // One it doesn't offer: the one it prefers.
    drm->setModeChooser([](uint64_t) -> std::optional<refresh::Mode> { return refresh::Mode{7680, 4320, 60}; });
    ASSERT_TRUE(drm->rescan());
    ASSERT_TRUE(drm->forceEnableDisplay());
    EXPECT_EQ(pref.width, drm->outputs()[1].mode.width_);
    EXPECT_EQ(pref.hz, drm->outputs()[1].mode.refresh_rate_);
}

TEST(Lid, OnlyTheLaptopsScreenIsDarkWithAMonitor) {
    static_assert(lid::wanted(false, false).panel && !lid::wanted(false, false).closed);
    static_assert(lid::wanted(true, false).panel && lid::wanted(true, false).closed);
    static_assert(lid::wanted(false, true).panel && !lid::wanted(false, true).closed);
    static_assert(!lid::wanted(true, true).panel && !lid::wanted(true, true).closed);
}

}  // namespace
}  // namespace fbx::xserver

// ── As chosen in Settings (screens.h) ──────────────────────────────────────

namespace fbx::xserver {

class Arranged : public TwoMonitors {
protected:
    void SetUp() override {
        TwoMonitors::SetUp();
        if (IsSkipped()) return;      // (it only ended the one above)
        sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
        start();
    }
    void use(const char* chosen, bool lid = false) {
        drm->use(fbx::xserver::screens::use(fbx::xserver::screens::parse(chosen), drm->hasMonitor(), lid));
        ASSERT_TRUE(drm->rescan());
        ASSERT_TRUE(drm->forceEnableDisplay());
    }
};

TEST_F(Arranged, TheMonitorIsKnown) {
    EXPECT_NE(0u, drm->monitor().key);
    EXPECT_EQ(drm->monitorKey(1), drm->monitor().key);
    EXPECT_FALSE(drm->isMonitor(0));
    EXPECT_TRUE(drm->isMonitor(1));
    EXPECT_EQ("Test TV", drm->monitor().name);
    EXPECT_EQ(640u, drm->panelSize().first);
    EXPECT_EQ(1920u, drm->monitor().width);
}

TEST_F(Arranged, TheMonitorAsTheMainOne) {
    use("both main");
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_TRUE(drm->isMonitor(0));
    EXPECT_TRUE(show(0, 0x111111));
    EXPECT_TRUE(show(1, 0x222222));
    EXPECT_EQ(0x111111u, sim_two_pixel(5, 5));
    EXPECT_EQ(0x222222u, sim_pixel(5, 5));
    use("both");
    EXPECT_FALSE(drm->isMonitor(0));
    EXPECT_TRUE(show(0, 0x333333));
    EXPECT_TRUE(show(1, 0x444444));
    EXPECT_EQ(0x333333u, sim_pixel(5, 5));
    EXPECT_EQ(0x444444u, sim_two_pixel(5, 5));
}

TEST_F(Arranged, OneScreenOnlyAndBothAgain) {
    for (int i = 0; i < 2; ++i) {
        use("laptop");
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_FALSE(drm->isMonitor(0));
        EXPECT_TRUE(drm->hasMonitor()) << "it's still plugged in";
        EXPECT_NE(0u, drm->monitor().key);
        EXPECT_FALSE(sim_two_lit()) << "off";
        EXPECT_TRUE(show(0, 0x555555));
        use("monitor");
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_TRUE(drm->isMonitor(0));
        EXPECT_TRUE(sim_two_lit());
        EXPECT_TRUE(show(0, 0x666666));
        EXPECT_EQ(0x666666u, sim_two_pixel(5, 5));
        xdrm_test_advance(1'000'000'000);
        EXPECT_EQ(0u, sim_light()) << "the laptop's screen is dark";
        use("both");
        ASSERT_EQ(2u, drm->outputs().size());
        EXPECT_TRUE(show(0, 0x777777));
        EXPECT_TRUE(show(1, 0x888888));
        xdrm_test_advance(1'000'000'000);
        EXPECT_GT(sim_light(), 0u);
        EXPECT_EQ(0x888888u, sim_two_pixel(5, 5));
    }
}

TEST_F(Arranged, TheSameOnBothIsAsLargeAsTheLaptops) {
    ASSERT_TRUE(drm->monitor().has_panels_size);
    use("same");
    ASSERT_EQ(2u, drm->outputs().size());
    EXPECT_EQ(drm->outputs()[0].mode.width_, drm->outputs()[1].mode.width_);
    EXPECT_EQ(drm->outputs()[0].mode.height_, drm->outputs()[1].mode.height_);
    EXPECT_EQ(drm->outputs()[1].mode.width_, 640u);
    EXPECT_TRUE(show(0, 0x999999));
    EXPECT_TRUE(show(1, 0x999999));
    EXPECT_EQ(0x999999u, sim_two_pixel(639, 479));
    use("both");
    EXPECT_EQ(drm->outputs()[1].mode.width_, 1920u) << "its own again";
    EXPECT_TRUE(show(1, 0xaaaaaa));
    EXPECT_EQ(0xaaaaaau, sim_two_pixel(1919, 1079));
}

}  // namespace fbx::xserver
