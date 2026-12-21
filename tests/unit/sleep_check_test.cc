// sleep_check.h: telling a real sleep from one the kernel refused, and why.

#include "xserver/sleep_check.h"
#include <gtest/gtest.h>

namespace sc = fbx::xserver::sleepcheck;

namespace {
// As this laptop's kernel wrote it (2026-12-22), the driver refusing S3.
constexpr std::string_view kRefused =
    "hmt0: 5 contacts with [C] properties. Report range [0:0] - [3200:2198]\n"
    "rtsx0: Suspend\n"
    "drmn0: suspend: the link is not ours to start (hw.xdrm_intel.panel_off)\n"
    "DEVICE_SUSPEND(drmn0) failed: 45\n"
    "DEVICE_SUSPEND(vgapci0) failed: 45\n"
    "rtsx0: Resume\n"
    "DEVICE_SUSPEND(pci0) failed: 45\n"
    "DEVICE_SUSPEND(pcib0) failed: 45\n"
    "DEVICE_SUSPEND(acpi0) failed: 45\n"
    "DEVICE_SUSPEND(nexus0) failed: 45\n"
    "acpi0: device_suspend failed\n";
}  // namespace

TEST(SleepCheck, AsleepIsTheWallClocksLead) {
    EXPECT_FALSE(sc::slept(11'000, 11'000));       // refused: both clocks ran
    EXPECT_FALSE(sc::slept(11'000, 10'500));       // (a little jitter)
    EXPECT_TRUE(sc::slept(20'000, 2'000));         // 18 s asleep
    EXPECT_EQ(sc::asleepMs(20'000, 2'000), 18'000);
    EXPECT_EQ(sc::asleepMs(1'000, 3'000), 0);      // a wall clock set back: not asleep
}

TEST(SleepCheck, TheDriversOwnReason) {
    EXPECT_EQ(sc::refusal("", kRefused),
              "drmn0: the link is not ours to start (hw.xdrm_intel.panel_off)");
}

TEST(SleepCheck, OnlyTheDeviceWhenItSaysNothing) {
    const std::string_view log = "rtsx0: Suspend\nDEVICE_SUSPEND(hdac0) failed: 6\nacpi0: device_suspend failed\n";
    EXPECT_EQ(sc::refusal("", log), "hdac0 refused (error 6)");
}

TEST(SleepCheck, NothingRefused) {
    EXPECT_EQ(sc::refusal("", "rtsx0: Suspend\nrtsx0: Resume\n"), "");
    EXPECT_EQ(sc::refusal("", ""), "");
}

TEST(SleepCheck, OnlyWhatCameAfterTheRequest) {
    // An old refusal, then the request (its tail), then nothing refused.
    const std::string before = std::string(kRefused) + "wlan0: link UP\n";
    const std::string tail = sc::tail(before);
    EXPECT_EQ(sc::refusal(tail, before + "rtsx0: Suspend\nrtsx0: Resume\n"), "");
    // The same, then a refusal of its own.
    EXPECT_EQ(sc::refusal(tail, before + "DEVICE_SUSPEND(hdac0) failed: 6\nacpi0: device_suspend failed\n"),
              "hdac0 refused (error 6)");
}

TEST(SleepCheck, TheLastOfTwoRefusals) {
    const std::string log = std::string(kRefused) + "DEVICE_SUSPEND(hdac0) failed: 6\nacpi0: device_suspend failed\n";
    EXPECT_EQ(sc::refusal("", log), "hdac0 refused (error 6)");
}

TEST(SleepCheck, PrioritiesAndCarriageReturns) {
    EXPECT_EQ(sc::refusal("", "<6>drmn0: suspend: no\r\n<3>acpi0: device_suspend failed\n"), "drmn0: no");
}

TEST(SleepCheck, AStrangerSayingSuspendIsNoDriver) {
    // "x y: suspend: ..." has a space before the colon: not a device's name.
    EXPECT_EQ(sc::refusal("", "some text: suspend: hi\nDEVICE_SUSPEND(drmn0) failed: 45\n"
                              "acpi0: device_suspend failed\n"),
              "drmn0 refused (error 45)");
}

TEST(SleepCheck, TheKernelLogReads) {
    // kern.msgbuf is readable here (security.bsd.unprivileged_read_msgbuf=1 by
    // default); in a jail or with it 0, "" is the answer, not a crash.
    (void)sc::kernelLog();
    SUCCEED();
}
