// Copy scanout (a display that can't show the renderer's buffers): the compositor's
// DrmDevice driving a real xdrm_fb, whose core runs in this process (kernel/xdrm).
#include <gtest/gtest.h>

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstring>
#include <set>
#include <vector>

#include "xdrm_test.h"
#include "xserver/drm_device.h"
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

constexpr uint32_t W = 160, H = 120;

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

class CopyScanout : public ::testing::Test {
protected:
    std::vector<uint32_t> screen = std::vector<uint32_t>(W * H, 0x00555555);  // the console's
    TestSeat seat;
    std::unique_ptr<DrmDevice> drm;

    void SetUp() override {
        if (access("/dev/dri/card0", F_OK) != 0) GTEST_SKIP() << "DrmDevice looks for /dev/dri";
        xdrm_test_screen s{};
        s.pixels = screen.data();
        s.width = W; s.height = H; s.stride = W * 4; s.bpp = 32;
        s.rmask = 0xff0000; s.gmask = 0xff00; s.bmask = 0xff;
        ASSERT_EQ(0, xdrm_test_fb_device(&s));
        auto r = DrmDevice::create(seat);
        ASSERT_TRUE(r);
        drm = std::move(*r);
        ASSERT_TRUE(drm->discoverResources());
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_EQ(W, drm->outputs()[0].mode.width_);
    }
    void TearDown() override {
        drm.reset();
        xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations()) << "leaked buffers";
        EXPECT_TRUE(mapped().empty()) << "leaked mappings";
    }
    uint32_t at(uint32_t x, uint32_t y) const { return screen[y * W + x]; }
    // A frame whose pixels say where they are, with extra bytes at each line's end.
    static constexpr uint32_t kStride = W * 4 + 64;
    static std::vector<uint8_t> frame(uint32_t tag) {
        std::vector<uint8_t> f(kStride * H, 0xee);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint32_t v = tag << 16 | y << 8 | x;
                std::memcpy(&f[y * kStride + x * 4], &v, 4);
            }
        return f;
    }
    void vblank() { xdrm_test_advance(17'000'000); drm->handleEvent(); }
};

TEST_F(CopyScanout, FramesReachTheScreen) {
    EXPECT_FALSE(drm->canImportBuffers());
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    EXPECT_EQ(0u, at(5, 5));  // on, and black until the first frame

    bool pending = true;
    int flips = 0;
    drm->setFlipCallback([&](uint32_t, uint32_t, uint32_t, uint32_t) { ++flips; });
    for (uint32_t tag = 1; tag <= 5; ++tag) {
        pending = true;
        auto f = frame(tag);
        ASSERT_TRUE(drm->presentPixels(0, f.data(), kStride, &pending)) << tag;
        EXPECT_TRUE(pending);
        vblank();
        EXPECT_FALSE(pending);
        EXPECT_EQ(int(tag), flips);
        EXPECT_EQ(tag << 16, at(0, 0));
        EXPECT_EQ(tag << 16 | (H - 1) << 8 | (W - 1), at(W - 1, H - 1));
    }
}

// Only what changed is copied, and each of the two buffers gets what the other did.
TEST_F(CopyScanout, OnlyWhatChangedIsCopied) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    bool pending = true;
    const auto show = [&](const std::vector<uint8_t>& f, const std::vector<fbx::xserver::PixelRect>& changed) {
        auto r = drm->presentPixels(0, f.data(), kStride, &pending, &changed);
        vblank();
        return r.has_value();
    };
    // The first into each is all of it, whatever's said.
    ASSERT_TRUE(show(frame(1), {{0, 0, 1, 1}}));
    EXPECT_EQ(1u << 16 | (H - 1) << 8 | (W - 1), at(W - 1, H - 1));
    ASSERT_TRUE(show(frame(2), {{0, 0, int(W), int(H)}}));
    EXPECT_EQ(2u << 16 | 7 << 8 | 7, at(7, 7));
    // (The buffer frame 1 went to lacks frame 2's change too, but the display doesn't.)
    ASSERT_TRUE(show(frame(3), {{10, 10, 20, 20}}));
    EXPECT_EQ(3u << 16 | 15 << 8 | 15, at(15, 15));
    EXPECT_EQ(2u << 16 | 7 << 8 | 7, at(7, 7));
    ASSERT_TRUE(show(frame(4), {{30, 30, 40, 40}}));
    EXPECT_EQ(4u << 16 | 35 << 8 | 35, at(35, 35));
    EXPECT_EQ(3u << 16 | 15 << 8 | 15, at(15, 15));
    EXPECT_EQ(2u << 16 | 7 << 8 | 7, at(7, 7));        // unchanged, and so not copied
    EXPECT_EQ(2u << 16 | 10 << 8 | 50, at(50, 10));
    // Off the screen's edges: no further.
    ASSERT_TRUE(show(frame(5), {{-5, -5, 2, 2}, {int(W) - 2, int(H) - 2, int(W) + 9, int(H) + 9}}));
    EXPECT_EQ(5u << 16, at(0, 0));
    EXPECT_EQ(5u << 16 | (H - 1) << 8 | (W - 1), at(W - 1, H - 1));
    // Nothing said: all of it.
    auto f = frame(6);
    ASSERT_TRUE(drm->presentPixels(0, f.data(), kStride, &pending));
    vblank();
    EXPECT_EQ(6u << 16 | 7 << 8 | 7, at(7, 7));
}

// The display fetches only what changed since the frame it shows: also what a frame that
// was refused in between had changed.
TEST_F(CopyScanout, TheDisplayFetchesOnlyWhatChanged) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    bool pending = true;
    auto f = frame(1);
    const auto show = [&](std::vector<fbx::xserver::PixelRect> changed) {
        return drm->presentPixels(0, f.data(), kStride, &pending, &changed).has_value();
    };
    for (int i = 0; i < 2; ++i) {   // (both buffers had everything)
        ASSERT_TRUE(show({{0, 0, int(W), int(H)}}));
        vblank();
    }
    std::fill(screen.begin(), screen.end(), 0x123456u);   // what isn't fetched stays
    ASSERT_TRUE(show({{10, 10, 20, 20}}));
    EXPECT_FALSE(show({{100, 80, 110, 90}}));             // too early
    vblank();
    ASSERT_TRUE(show({{150, 5, 155, 8}}));
    vblank();
    EXPECT_EQ(1u << 16 | 15 << 8 | 15, at(15, 15));
    EXPECT_EQ(1u << 16 | 85 << 8 | 105, at(105, 85));     // the refused one's
    EXPECT_EQ(1u << 16 | 6 << 8 | 152, at(152, 6));
    EXPECT_EQ(0x123456u, at(5, 5));
    EXPECT_EQ(0x123456u, at(50, 110));
}

// Too early (the last flip isn't done): refused, and the next frame is fine.
TEST_F(CopyScanout, AFrameTooEarlyIsRefused) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    bool pending = true;
    auto a = frame(1), b = frame(2), c = frame(3);
    ASSERT_TRUE(drm->presentPixels(0, a.data(), kStride, &pending));
    EXPECT_FALSE(drm->presentPixels(0, b.data(), kStride, &pending));
    EXPECT_EQ(1u << 16 | 7 << 8 | 7, at(7, 7));
    vblank();
    ASSERT_TRUE(drm->presentPixels(0, c.data(), kStride, &pending));
    vblank();
    EXPECT_EQ(3u << 16 | 7 << 8 | 7, at(7, 7));
    EXPECT_FALSE(drm->presentPixels(0, a.data(), W * 4 - 1));
    EXPECT_FALSE(drm->presentPixels(1, a.data(), kStride));
}

TEST_F(CopyScanout, SleepWakeAndCursor) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    ASSERT_TRUE(drm->initCursor());
    bool pending = true;
    auto f = frame(9);
    ASSERT_TRUE(drm->presentPixels(0, f.data(), kStride, &pending));
    vblank();
    EXPECT_TRUE(drm->setDpms(false));
    EXPECT_EQ(0u, at(100, 100));
    EXPECT_TRUE(drm->setDpms(true));
    EXPECT_EQ(9u << 16 | 100 << 8 | 100, at(100, 100));  // the picture comes back

    auto differs = [&] {
        int n = 0;
        for (uint32_t y = 0; y < 40; ++y)
            for (uint32_t x = 0; x < 40; ++x)
                n += at(x + 50, y + 50) != (9u << 16 | (y + 50) << 8 | (x + 50));
        return n;
    };
    drm->moveCursor(0, 60, 60);
    EXPECT_GT(differs(), 50);
    drm->hideCursor(0);
    EXPECT_EQ(0, differs());
}

// A monitor re-plug enables the display again: what was shown stays.
TEST_F(CopyScanout, EnablingAgainKeepsThePicture) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    bool pending = true;
    auto f = frame(4);
    ASSERT_TRUE(drm->presentPixels(0, f.data(), kStride, &pending));
    vblank();
    ASSERT_TRUE(drm->rescan());
    ASSERT_TRUE(drm->forceEnableDisplay());
    EXPECT_EQ(4u << 16 | 3 << 8 | 3, at(3, 3));
}

TEST_F(CopyScanout, TheConsoleGetsTheScreenBack) {
    drm->setCopyScanout(true);
    ASSERT_TRUE(drm->forceEnableDisplay());
    bool pending = true;
    auto f = frame(1);
    ASSERT_TRUE(drm->presentPixels(0, f.data(), kStride, &pending));  // flip still under way
    EXPECT_EQ(0u, xdrm_test_console_restores());
    drm.reset();
    EXPECT_EQ(1u, xdrm_test_console_restores());
}

}  // namespace
}  // namespace fbx::xserver
