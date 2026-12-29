// Pure parser for /dev/sndstat audio output sinks.

#include "xserver/audio_output.h"
#include "xserver/audio_sinks.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::audio;

namespace {
constexpr const char* kSndstat =
    "Installed devices:\n"
    "pcm0: <Realtek ALC294 (Analog 2.0+HP/4ch)> (play/rec) default\n"
    "pcm1: <Intel Kaby Lake (HDMI/DP 8ch)> (play)\n"
    "No devices installed from userspace.\n";
}

TEST(AudioSinks, ParsesPlayDevicesWithActiveMarker) {
    auto s = parseSndstat(kSndstat);
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].id, "pcm0");
    EXPECT_EQ(s[0].name, "Realtek ALC294 (Analog 2.0+HP/4ch)");  // inner parens kept
    EXPECT_TRUE(s[0].active);                                    // "default"
    EXPECT_EQ(s[1].id, "pcm1");
    EXPECT_EQ(s[1].name, "Intel Kaby Lake (HDMI/DP 8ch)");
    EXPECT_FALSE(s[1].active);
}

TEST(AudioSinks, ExcludesRecordOnlyAndNonDeviceLines) {
    auto s = parseSndstat(
        "Installed devices:\n"
        "pcm2: <USB Microphone> (rec)\n"            // no play → not a sink
        "No devices installed from userspace.\n");
    EXPECT_TRUE(s.empty());
}

TEST(AudioSinks, EmptyInput) {
    EXPECT_TRUE(parseSndstat("").empty());
}

TEST(AudioSinks, UnitOfId) {
    EXPECT_EQ(unitOfId("pcm0"), 0u);
    EXPECT_EQ(unitOfId("pcm7"), 7u);
    EXPECT_EQ(unitOfId("pcm13"), 13u);
    EXPECT_EQ(unitOfId("bogus"), UINT32_MAX);
    EXPECT_EQ(unitOfId("pcm"), UINT32_MAX);        // no digits
}

TEST(AudioSinks, Names) {
    using namespace fbx::xserver::audio;
    using K = fbx::shared::AudioDeviceKind;
    // This iMac's (the CS4206's outputs: speakers, the green jack, optical) and others'.
    const auto sinks = parseSndstat(
        "Installed devices:\n"
        "pcm0: <ATI R6xx (HDMI)> (play)\n"
        "pcm1: <Cirrus Logic CS4206 (Internal Analog 4.0/2.0)> (play/rec) default\n"
        "pcm2: <Cirrus Logic CS4206 (Analog)> (play/rec)\n"
        "pcm3: <Cirrus Logic CS4206 (Digital)> (play/rec)\n"
        "pcm4: <USB audio> (play)\n"
        "pcm5: <Other Chip (Analog)> (play)\n");
    const auto n = names(sinks);
    ASSERT_EQ(n.size(), 6u);
    EXPECT_EQ(n[0].name, "HDMI");         EXPECT_EQ(n[0].kind, K::Hdmi);
    EXPECT_EQ(n[1].name, "Speakers");     EXPECT_EQ(n[1].kind, K::Speakers);
    EXPECT_EQ(n[2].name, "Headphones");   EXPECT_EQ(n[2].kind, K::Headphones);
    EXPECT_EQ(n[3].name, "Digital Out");  EXPECT_EQ(n[3].kind, K::Digital);
    EXPECT_EQ(n[4].name, "USB audio");    EXPECT_EQ(n[4].kind, K::Unknown);
    EXPECT_EQ(n[5].name, "Headphones 2"); EXPECT_EQ(n[5].kind, K::Headphones);
}

TEST(AudioSinks, TheMonitorsNameForItsSound) {
    using namespace fbx::xserver::audio;
    using K = fbx::shared::AudioDeviceKind;
    std::vector<AudioSink> sinks{{"pcm0", "Realtek ALC294 (Analog 2.0+HP/4ch)", true},
                                 {"pcm1", "Intel Kaby Lake (HDMI/DP 8ch)", false}};
    auto n = names(sinks, "LG TV SSCR2");
    EXPECT_EQ(n[0].name, "Speakers / Headphones");
    EXPECT_EQ(n[1].name, "LG TV SSCR2");
    EXPECT_EQ(n[1].kind, K::Hdmi);
    EXPECT_EQ(names(sinks)[1].name, "HDMI") << "no monitor";
    // Two of them: which is the monitor's isn't known, so they keep their words.
    sinks.push_back({"pcm2", "Intel Kaby Lake (HDMI/DP 8ch)", false});
    n = names(sinks, "LG TV SSCR2");
    EXPECT_EQ(n[1].name, "HDMI");
    EXPECT_EQ(n[2].name, "HDMI 2");
}

TEST(AudioSinks, EachOutputsOwnVolume) {
    using fbx::xserver::audio::mixerOf;
    EXPECT_EQ(mixerOf("/dev/dsp1"), "/dev/mixer1");
    EXPECT_EQ(mixerOf("/dev/dsp12"), "/dev/mixer12");
    EXPECT_EQ(mixerOf("/dev/dsp"), "/dev/mixer");
    EXPECT_EQ(mixerOf("bt:00:11:22:33:44:55"), "/dev/mixer");
    EXPECT_EQ(mixerOf("/dev/dsp1.0"), "/dev/mixer");
    EXPECT_EQ(mixerOf("/dev/dsp/../x"), "/dev/mixer");
    EXPECT_EQ(mixerOf(""), "/dev/mixer");
}

TEST(AudioSinks, DescribeTheDriversWords) {
    using namespace fbx::xserver::audio;
    using K = fbx::shared::AudioDeviceKind;
    // A laptop's: speakers that hand over to the headphone jack.
    EXPECT_EQ(describe("Realtek ALC294 (Analog 2.0+HP/4ch)").name, "Speakers / Headphones");
    EXPECT_EQ(describe("Realtek ALC294 (Analog 2.0+HP/4ch)").kind, K::Speakers);
    EXPECT_EQ(describe("Realtek ALC269 (Internal Analog 2.0+HP/2.0)").name, "Speakers / Headphones");
    EXPECT_EQ(describe("Intel Kaby Lake (HDMI/DP 8ch)").name, "HDMI");
    EXPECT_EQ(describe("Intel Kaby Lake (HDMI/DP 8ch)").kind, K::Hdmi);
    EXPECT_EQ(describe("Intel Tiger Lake (DisplayPort 8ch)").name, "DisplayPort");
    EXPECT_EQ(describe("Realtek ALC892 (Rear Analog 5.1/2.0)").name, "Line Out");
    EXPECT_EQ(describe("Realtek ALC892 (Rear Analog 5.1/2.0)").kind, K::LineOut);
    EXPECT_EQ(describe("Realtek ALC892 (Front Analog)").name, "Headphones");
    EXPECT_EQ(describe("Realtek ALC892 (Rear Digital)").name, "Digital Out");
    EXPECT_EQ(describe("Realtek ALC892 (Top Analog)").name, "Top Jack");
    // Not the driver's words: kept as they are.
    EXPECT_EQ(describe("Logitech USB Headset").name, "Logitech USB Headset");
    EXPECT_EQ(describe("Some Chip (Mystery 2ch)").name, "Mystery 2ch");
    EXPECT_EQ(describe("").name, "");
}

// An output pulled out while it plays, and plugged in again.
TEST(AudioOutput, IsLookedForAgainWhenItsGone) {
    using fbx::xserver::audio::OutputFile;
    OutputFile o;
    const auto t0 = OutputFile::Clock::time_point{} + std::chrono::hours(1);
    int asked = 0, there = -1;
    const auto open = [&] { ++asked; return there; };
    EXPECT_EQ(o.get(t0, open), -1);
    EXPECT_EQ(o.get(t0 + std::chrono::milliseconds(23), open), -1);
    EXPECT_EQ(asked, 1) << "asked for with every block";
    there = 7;
    EXPECT_EQ(o.get(t0 + OutputFile::kAgain, open), 7);
    EXPECT_EQ(o.get(t0 + OutputFile::kAgain * 5, open), 7);
    EXPECT_EQ(asked, 2) << "one that plays is left alone";
    o.fd = -1;                                   // (closed: it's gone)
    there = 9;
    EXPECT_EQ(o.get(t0 + OutputFile::kAgain * 6, open), 9);

    EXPECT_TRUE(OutputFile::isGone(-1, ENXIO));
    EXPECT_TRUE(OutputFile::isGone(-1, EBADF));
    EXPECT_FALSE(OutputFile::isGone(-1, EAGAIN)) << "full, not gone";
    EXPECT_FALSE(OutputFile::isGone(4096, ENXIO)) << "an old errno";
}
