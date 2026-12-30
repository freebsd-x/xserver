// The battery: FreeBSD's state bits, the times, and nearly empty → sleep.
#include "xserver/disk_room.h"
#include "xserver/battery_policy.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::battery;
using namespace std::chrono_literals;

TEST(Battery, StateFromFreeBSDBits) {
    EXPECT_EQ(protocolState(kDischarging, false), 0u);
    EXPECT_EQ(protocolState(kDischarging | kCritical, false), 0u);   // (5: was shown as "discharging" by luck)
    EXPECT_EQ(protocolState(kCharging, true), 1u);                   // (2: was never "charging")
    EXPECT_EQ(protocolState(kCharging | kCritical, true), 1u);       // (6)
    EXPECT_EQ(protocolState(kCritical, false), 0u);                  // (4: was taken for "charging")
    EXPECT_EQ(protocolState(0, true), 2u);                           // plugged in, not charging
    EXPECT_EQ(protocolState(kAbsent, true), 3u);
    EXPECT_TRUE(critical(kDischarging | kCritical));
    EXPECT_FALSE(critical(kDischarging));
    EXPECT_FALSE(critical(kAbsent));
}

TEST(Battery, Times) {
    EXPECT_EQ(minutesLeft(20000, 10000), 120u);          // 20 Wh at 10 W: 2 h
    EXPECT_EQ(minutesLeft(20000, 0), kUnknown);
    EXPECT_EQ(minutesLeft(kAcpiUnknown, 10000), kUnknown);
    EXPECT_EQ(minutesLeft(20000, kAcpiUnknown), kUnknown);
    EXPECT_EQ(minutesToFull(10000, 30000, 20000), 60u);  // 20 Wh to go at 20 W: 1 h
    EXPECT_EQ(minutesToFull(30000, 30000, 20000), 0u);
    EXPECT_EQ(minutesToFull(10000, kAcpiUnknown, 20000), kUnknown);
    EXPECT_EQ(minutesToFull(10000, 30000, 0), kUnknown);
}

TEST(Battery, NearlyEmptyWarnsThenSleeps) {
    CriticalWatch w;
    const auto t0 = CriticalWatch::Clock::time_point{} + 1000s;
    EXPECT_EQ(w.step(true, 30, false, t0), CriticalWatch::Do::Nothing);
    EXPECT_EQ(w.step(true, 5, false, t0), CriticalWatch::Do::Warn);
    EXPECT_EQ(w.step(true, 5, false, t0 + 30s), CriticalWatch::Do::Nothing);
    EXPECT_EQ(w.step(true, 4, false, t0 + 60s), CriticalWatch::Do::Sleep);
    // Woken, still unplugged: asleep again a minute later, not at once.
    EXPECT_EQ(w.step(true, 4, false, t0 + 90s), CriticalWatch::Do::Nothing);
    EXPECT_EQ(w.step(true, 4, false, t0 + 120s), CriticalWatch::Do::Sleep);
}

TEST(Battery, PluggedInInTimeStaysAwake) {
    CriticalWatch w;
    const auto t0 = CriticalWatch::Clock::time_point{} + 1000s;
    EXPECT_EQ(w.step(true, 3, false, t0), CriticalWatch::Do::Warn);
    EXPECT_EQ(w.step(false, 3, false, t0 + 60s), CriticalWatch::Do::Nothing);
    EXPECT_EQ(w.step(false, 3, false, t0 + 600s), CriticalWatch::Do::Nothing);
    // Unplugged again: warned again first.
    EXPECT_EQ(w.step(true, 3, false, t0 + 601s), CriticalWatch::Do::Warn);
}

TEST(Battery, CriticalBitCountsAboveFivePercent) {
    CriticalWatch w;
    const auto t0 = CriticalWatch::Clock::time_point{} + 1000s;
    EXPECT_EQ(w.step(true, 9, true, t0), CriticalWatch::Do::Warn);   // a worn battery says critical at 9%
    EXPECT_EQ(w.step(true, 9, true, t0 + 60s), CriticalWatch::Do::Sleep);
}

// (The other thing that runs out, and is told of in time.)
TEST(DiskRoom, ToldOnceAndAgainWhenItsWorse) {
    using fbx::xserver::DiskRoom;
    using Say = DiskRoom::Say;
    constexpr uint64_t mb = 1ull << 20;
    DiskRoom r;
    EXPECT_EQ(r.look(5000 * mb), Say::Nothing);
    EXPECT_EQ(r.look(1000 * mb), Say::NearlyFull);
    EXPECT_EQ(r.look(900 * mb), Say::Nothing);
    EXPECT_EQ(r.look(1100 * mb), Say::Nothing);              // about the line: not again
    EXPECT_EQ(r.look(1000 * mb), Say::Nothing);
    EXPECT_EQ(r.look(50 * mb), Say::Full);
    EXPECT_EQ(r.look(0), Say::Nothing);
    EXPECT_EQ(r.look(150 * mb), Say::Nothing);
    EXPECT_EQ(r.look(50 * mb), Say::Nothing);
    EXPECT_EQ(r.look(300 * mb), Say::Nothing);               // some room, though little still
    EXPECT_EQ(r.look(50 * mb), Say::Full);
    EXPECT_EQ(r.look(2000 * mb), Say::Nothing);
    EXPECT_EQ(r.look(1000 * mb), Say::NearlyFull);           // there was room in between
    DiskRoom full;                                           // so from the start: one notice, not two
    EXPECT_EQ(full.look(10 * mb), Say::Full);
    EXPECT_EQ(full.look(10 * mb), Say::Nothing);
}

// devd's lines: only the charger's are, plugged in or pulled out; not a battery's, nor a
// device that only names it.
TEST(Battery, ChargerNewsFromDevd) {
    EXPECT_TRUE(chargerNews("!system=ACPI subsystem=ACAD type=\\_SB_.AC0 notify=0x01\n"));
    EXPECT_TRUE(chargerNews("!system=ACPI subsystem=ACAD type=\\_SB_.ADP1 notify=0x00\n"));
    EXPECT_TRUE(chargerNews("+ugen0.3 vendor=0x8087\n!system=ACPI subsystem=ACAD type=AC notify=0x00\n"));
    EXPECT_FALSE(chargerNews("!system=ACPI subsystem=CMBAT type=\\_SB_.BAT0 notify=0x80\n"));
    EXPECT_FALSE(chargerNews("!system=ACPI subsystem=Lid type=\\_SB_.LID0 notify=0x00\n"));
    EXPECT_FALSE(chargerNews("+da0 at bus=0 subsystem=ACAD system=ACPI \n"));
    EXPECT_FALSE(chargerNews(""));
}
