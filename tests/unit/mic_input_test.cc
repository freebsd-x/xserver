// The microphone through the desktop (mic_input.h): the built-in input (silent, as in
// a headless run), a headset's added and recorded (started once, stopped when nobody
// records it), chosen and not, muted, gone; and the converter between rates.
#include "xserver/mic_input.h"

#include <gtest/gtest.h>
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace fbx::xserver;
using namespace fbx::shared;

namespace {

// Up to `want` samples from a recording's socket, within `ms`.
std::vector<int16_t> readSamples(int fd, size_t want, int ms = 2000) {
    std::vector<int16_t> got;
    std::vector<uint8_t> pending;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (got.size() < want && std::chrono::steady_clock::now() < end) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 50) <= 0) continue;
        uint8_t b[4096];
        const ssize_t n = ::read(fd, b, sizeof(b));
        if (n <= 0) break;
        pending.insert(pending.end(), b, b + n);
        while (pending.size() >= 2) { got.push_back(int16_t(pending[0] | pending[1] << 8)); pending.erase(pending.begin(), pending.begin() + 2); }
    }
    return got;
}

bool closedSoon(int fd, int ms = 2000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 50) > 0) {
            uint8_t b[4096];
            if (::read(fd, b, sizeof(b)) <= 0) return true;
        }
    }
    return false;
}

AudioInputRequest ask(uint32_t rate, uint32_t channels = 1) {
    AudioInputRequest r{};
    r.sample_rate_ = rate;
    r.channels_ = channels;
    return r;
}

// Each test from nothing: no source, no recording, automatic.
void fresh() {
    mic::stopAll();
    for (const auto& in : mic::inputs()) if (in.path != "/dev/dsp") mic::removeSource(in.path);
    mic::setDefault("");
    mic::setMuted(false);
}

struct Headset {
    int starts = 0, stops = 0;
    bool fails = false;
    mic::Source source(const char* path = "bt:84ac6044106d", const char* name = "QCY-T13") {
        return {path, name, 8000, [this] { ++starts; return !fails; }, [this] { ++stops; }};
    }
};

}  // namespace

TEST(Resampler, DoublesAndKeepsItsPlace) {
    mic::Resampler r(8000, 16000, 1);
    std::vector<int16_t> out, all;
    std::vector<int16_t> in(80);
    // A 400 Hz sine, in four blocks: twice the samples, and no step between blocks.
    for (int b = 0; b < 4; ++b) {
        for (int i = 0; i < 80; ++i) in[size_t(i)] = int16_t(10000 * std::sin(2 * M_PI * 400 * (b * 80 + i) / 8000.0));
        r.convert(in, out);
        all.insert(all.end(), out.begin(), out.end());
    }
    EXPECT_NEAR(double(all.size()), 640.0, 2.0);
    double worst = 0;
    for (size_t i = 2; i < all.size(); ++i)
        worst = std::max(worst, std::abs(all[i] - 10000 * std::sin(2 * M_PI * 400 * (double(i) - 2) / 16000.0)));
    EXPECT_LT(worst, 400.0);   // (linear: within a few percent of the sine, a sample late)
}

TEST(Resampler, StereoAndDown) {
    mic::Resampler two(8000, 8000, 2);
    std::vector<int16_t> out;
    const std::vector<int16_t> in{1, 2, 3, 4};
    two.convert(in, out);
    ASSERT_GE(out.size(), 6u);
    EXPECT_EQ(out[0], out[1]);                       // (each sample on both channels)
    mic::Resampler down(48000, 16000, 1);
    std::vector<int16_t> big(4800, 7);
    down.convert(big, out);
    EXPECT_NEAR(double(out.size()), 1600.0, 2.0);
    EXPECT_EQ(out[100], 7);
}

TEST(MicInput, BuiltinIsSilenceInAHeadlessRun) {
    mic::setSilent();
    UniqueFd fd;
    const auto r = mic::open(ask(16000), "test", fd);
    ASSERT_EQ(r.status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_STREQ(r.path_, "/dev/dsp");
    EXPECT_EQ(r.sample_rate_, 16000u);
    const auto s = readSamples(fd.get(), 1600);      // 0.1 s
    ASSERT_EQ(s.size(), 1600u);
    for (int16_t v : s) ASSERT_EQ(v, 0);
    fd = UniqueFd();                                 // (its thread ends: nothing to see but no crash)
    // Odd requests are brought into range.
    UniqueFd g;
    const auto odd = mic::open(ask(1000000, 7), "test", g);
    EXPECT_EQ(odd.sample_rate_, 48000u);
    EXPECT_EQ(odd.channels_, 1u);
    const auto none = mic::open(ask(0, 0), "test", g);
    EXPECT_EQ(none.sample_rate_, 16000u);
}

TEST(MicInput, AHeadsetIsUsedWhileItsThere) {
    fresh();
    Headset h;
    mic::addSource(h.source());
    ASSERT_EQ(mic::inputs().size(), 2u);
    EXPECT_EQ(mic::defaultPath(), "bt:84ac6044106d");
    EXPECT_TRUE(mic::inputs()[1].is_default);

    UniqueFd a, b;
    auto r = mic::open(ask(16000), "Assistant", a);
    ASSERT_EQ(r.status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_STREQ(r.name_, "QCY-T13");
    r = mic::open(ask(8000, 2), "Recorder", b);
    ASSERT_EQ(r.status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_EQ(h.starts, 1);                          // its voice link: once for both

    std::vector<int16_t> block(80);
    for (int i = 0; i < 80; ++i) block[size_t(i)] = int16_t(i * 100);
    mic::deliver("bt:84ac6044106d", block, 8000);
    EXPECT_NEAR(double(readSamples(a.get(), 159, 500).size()), 159.0, 2.0);   // 16 kHz: twice
    EXPECT_NEAR(double(readSamples(b.get(), 160, 500).size()), 160.0, 2.0);   // 8 kHz stereo

    (void)readSamples(a.get(), 100000, 200);         // (what's left of the block)
    (void)readSamples(b.get(), 100000, 200);
    // Muted: silence.
    mic::setMuted(true);
    mic::deliver("bt:84ac6044106d", block, 8000);
    for (int16_t v : readSamples(a.get(), 150, 500)) ASSERT_EQ(v, 0);
    mic::setMuted(false);

    // One app stops: the other goes on; both: the link closes.
    a = UniqueFd();
    mic::deliver("bt:84ac6044106d", block, 8000);
    EXPECT_EQ(h.stops, 0);
    EXPECT_FALSE(readSamples(b.get(), 10, 500).empty());
    b = UniqueFd();
    mic::deliver("bt:84ac6044106d", block, 8000);
    EXPECT_EQ(h.stops, 1);

    // Opened again, then the headset goes: the recording ends; the built-in one again.
    UniqueFd c;
    ASSERT_EQ(mic::open(ask(16000), "Assistant", c).status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_EQ(h.starts, 2);
    mic::removeSource("bt:84ac6044106d");
    EXPECT_TRUE(closedSoon(c.get()));
    EXPECT_EQ(h.stops, 2);
    EXPECT_EQ(mic::defaultPath(), "/dev/dsp");
    EXPECT_EQ(mic::inputs().size(), 1u);
}

TEST(MicInput, ChangesAreTold) {
    fresh();
    std::atomic<int> told{0};
    mic::onChanged([&] { ++told; });
    Headset h;
    mic::addSource(h.source());
    EXPECT_EQ(told.load(), 1);
    EXPECT_FALSE(mic::inputs()[1].chosen);           // (used, automatically)
    EXPECT_TRUE(mic::inputs()[1].is_default);
    mic::setDefault("/dev/dsp");
    EXPECT_EQ(told.load(), 2);
    EXPECT_TRUE(mic::inputs()[0].chosen);
    EXPECT_TRUE(mic::inputs()[0].is_default);
    EXPECT_FALSE(mic::inputs()[1].is_default);
    mic::removeSource("bt:84ac6044106d");
    EXPECT_EQ(told.load(), 3);
    mic::onChanged({});
}

TEST(MicInput, ChoosingAndFailing) {
    fresh();
    Headset h;
    mic::addSource(h.source());
    // The built-in one chosen: a headset there isn't used.
    mic::setDefault("/dev/dsp");
    EXPECT_EQ(mic::defaultPath(), "/dev/dsp");
    UniqueFd a;
    EXPECT_STREQ(mic::open(ask(16000), "x", a).path_, "/dev/dsp");
    EXPECT_EQ(h.starts, 0);
    a = UniqueFd();
    // The headset chosen: recording it; then automatic again with it chosen away.
    mic::setDefault("bt:84ac6044106d");
    UniqueFd b;
    ASSERT_EQ(mic::open(ask(16000), "x", b).status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_EQ(h.starts, 1);
    mic::setDefault("/dev/dsp");                     // (its recording ends, its link closes)
    EXPECT_TRUE(closedSoon(b.get()));
    EXPECT_EQ(h.stops, 1);
    mic::setDefault("");
    // Its link won't open: Failed, nothing kept.
    h.fails = true;
    UniqueFd c;
    EXPECT_EQ(mic::open(ask(16000), "x", c).status_, uint32_t(AudioInputStatus::Failed));
    EXPECT_FALSE(c);
    h.fails = false;
    // Blocked (Privacy): every recording ends.
    UniqueFd d;
    ASSERT_EQ(mic::open(ask(16000), "x", d).status_, uint32_t(AudioInputStatus::Ok));
    mic::blocked();
    EXPECT_TRUE(closedSoon(d.get()));
    EXPECT_EQ(h.stops, 2);
    mic::removeSource("bt:84ac6044106d");
}

// A headless run's test microphone (FBX_TEST_MIC): each recording opened plays the next
// file, at a device's pace, then silence; with none left, silence; and it's named so.
TEST(MicInput, TestRecordingsThenSilence) {
    mic::setSilent();
    char dir[] = "/tmp/mic_input_test.XXXXXX";
    ASSERT_NE(::mkdtemp(dir), nullptr);
    const std::string a = std::string(dir) + "/a.raw", b = std::string(dir) + "/b.raw";
    const auto write = [](const std::string& p, size_t n, int16_t v) {
        std::vector<int16_t> s(n, v);
        FILE* f = std::fopen(p.c_str(), "wb");
        ASSERT_NE(f, nullptr);
        std::fwrite(s.data(), sizeof(int16_t), s.size(), f);
        std::fclose(f);
    };
    write(a, 3200, 1000);    // 0.2 s at 16 kHz
    write(b, 1600, -500);    // 0.1 s
    mic::setTestRecordings({a, b});
    EXPECT_EQ(mic::inputs()[0].name, "Test Microphone");

    UniqueFd fd;
    const auto r = mic::open(ask(16000), "test", fd);
    ASSERT_EQ(r.status_, uint32_t(AudioInputStatus::Ok));
    EXPECT_STREQ(r.name_, "Test Microphone");
    const auto t0 = std::chrono::steady_clock::now();
    const auto s = readSamples(fd.get(), 4800);      // the recording, then 0.1 s of silence
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    ASSERT_EQ(s.size(), 4800u);
    for (size_t i = 0; i < 3200; ++i) ASSERT_EQ(s[i], 1000) << i;
    for (size_t i = 3200; i < 4800; ++i) ASSERT_EQ(s[i], 0) << i;
    EXPECT_GT(took, 0.2);                            // as a device gives it, not all at once
    fd = UniqueFd();

    // The next opened gets the next file, at the rate and channels it asked for.
    const auto r2 = mic::open(ask(8000, 2), "test", fd);
    ASSERT_EQ(r2.status_, uint32_t(AudioInputStatus::Ok));
    const auto s2 = readSamples(fd.get(), 1600);    // 0.1 s at 8 kHz, stereo
    ASSERT_EQ(s2.size(), 1600u);
    for (size_t i = 0; i < 1590; ++i) ASSERT_EQ(s2[i], -500) << i;
    fd = UniqueFd();

    // None left: silence.
    mic::open(ask(16000), "test", fd);
    for (int16_t v : readSamples(fd.get(), 1600)) ASSERT_EQ(v, 0);
    fd = UniqueFd();

    // A file that isn't there plays nothing (silence), and none at all ends it.
    mic::setTestRecordings({std::string(dir) + "/missing.raw"});
    mic::open(ask(16000), "test", fd);
    for (int16_t v : readSamples(fd.get(), 800)) ASSERT_EQ(v, 0);
    fd = UniqueFd();
    mic::setTestRecordings({});
    EXPECT_EQ(mic::inputs()[0].name, "Built-in Microphone");
    std::remove(a.c_str());
    std::remove(b.c_str());
    ::rmdir(dir);
}
