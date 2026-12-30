// The headset microphone's side (hfp_gateway.h): the byte the samples start on, found
// from the sound; and the gateway with socketpairs for the headset's two channels.
#include "xserver/hfp_gateway.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <thread>

using namespace fbx::xserver::hfp;

namespace {

// Speech-like: a sum of tones.
int16_t voiceAt(size_t i, double amp = 8000) {
    const double t = double(i) / 8000.0;
    return int16_t(amp * (0.6 * std::sin(2 * M_PI * 220 * t) + 0.4 * std::sin(2 * M_PI * 530 * t)));
}

// As 16-bit bytes, little-endian (or big).
std::vector<uint8_t> voiceBytes(size_t samples, double amp = 8000, bool big = false) {
    std::vector<uint8_t> b;
    for (size_t i = 0; i < samples; ++i) {
        const auto v = uint16_t(voiceAt(i, amp));
        b.push_back(uint8_t(big ? v >> 8 : v & 0xFF));
        b.push_back(uint8_t(big ? v & 0xFF : v >> 8));
    }
    return b;
}

// The last `n` samples out are exactly what was sent there (sample i out is sample
// i + d sent, d the whole samples the dropped bytes made; the aligner keeps the
// stream's last bytes till more come).
bool endsExactly(const std::vector<int16_t>& out, size_t sent, double amp, size_t n = 2000) {
    if (out.size() < n || out.size() > sent) return false;
    for (size_t d = 0; d <= 2; ++d) {
        bool all = true;
        for (size_t i = out.size() - n; i < out.size() && all; ++i) all = out[i] == voiceAt(i + d, amp);
        if (all) return true;
    }
    return false;
}

double roughness(const std::vector<int16_t>& s, size_t from) {
    double sum = 0;
    for (size_t i = from + 1; i < s.size(); ++i) sum += std::abs(s[i] - s[i - 1]);
    return sum / double(s.size() - from - 1);
}

std::vector<int16_t> run(SampleAligner& a, const std::vector<uint8_t>& bytes, size_t packet = 48) {
    std::vector<int16_t> out;
    for (size_t i = 0; i < bytes.size(); i += packet)
        a.feed(std::span(bytes).subspan(i, std::min(packet, bytes.size() - i)), out);
    return out;
}

}  // namespace

TEST(SampleAligner, InStepStaysInStep) {
    SampleAligner a;
    const auto out = run(a, voiceBytes(8000));
    EXPECT_EQ(a.offset(), 0);
    EXPECT_GE(out.size(), 7000u);
    EXPECT_LT(roughness(out, 0), 1500.0);
}

TEST(SampleAligner, AByteInIsFound) {
    // As the iMac's adapter gives it: one byte more at the start.
    auto bytes = voiceBytes(8000);
    bytes.insert(bytes.begin(), uint8_t(0x5A));
    SampleAligner a;
    const auto out = run(a, bytes);
    EXPECT_EQ(a.offset(), 1);
    EXPECT_LT(roughness(out, 0), 1500.0);
}

TEST(SampleAligner, SilenceFirstThenSpeech) {
    std::vector<uint8_t> bytes(3200, 0);               // 0.2 s quiet
    const auto v = voiceBytes(8000);
    bytes.insert(bytes.end(), v.begin(), v.end());
    bytes.insert(bytes.begin(), uint8_t(0));           // (a byte in)
    SampleAligner a;
    const auto out = run(a, bytes);
    EXPECT_EQ(a.offset(), 1);
    EXPECT_LT(roughness(out, 3000), 1500.0);           // the speech, read right
}

TEST(SampleAligner, ALostByteLaterIsFollowed) {
    auto bytes = voiceBytes(8000);
    bytes.erase(bytes.begin() + 8001);                 // a byte lost half way
    SampleAligner a;
    const auto out = run(a, bytes);
    EXPECT_LT(roughness(out, 4400), 1500.0);           // (after it, read right again)
}

TEST(SampleAligner, LittleEndianIsKept) {
    SampleAligner a;
    const auto out = run(a, voiceBytes(16000));
    EXPECT_TRUE(a.orderDecided());
    EXPECT_FALSE(a.bigEndian());
    EXPECT_EQ(a.offset(), 0);
    EXPECT_TRUE(endsExactly(out, 16000, 8000));
}

TEST(SampleAligner, BigEndianIsReadExactly) {
    // Read a byte in as little-endian it is nearly right: told apart by the second
    // differences, and then every sample is as it was sent.
    for (const double amp : {800.0, 8000.0, 20000.0}) {
        SampleAligner a;
        const auto out = run(a, voiceBytes(16000, amp, /*big=*/true));
        EXPECT_TRUE(a.orderDecided()) << amp;
        EXPECT_TRUE(a.bigEndian()) << amp;
        EXPECT_EQ(a.offset(), 0) << amp;
        EXPECT_TRUE(endsExactly(out, 16000, amp)) << amp;
    }
}

TEST(SampleAligner, BigEndianAByteInIsReadExactly) {
    auto bytes = voiceBytes(16000, 8000, /*big=*/true);
    bytes.insert(bytes.begin(), uint8_t(0x5A));
    SampleAligner a;
    const auto out = run(a, bytes);
    EXPECT_TRUE(a.bigEndian());
    EXPECT_EQ(a.offset(), 1);
    EXPECT_TRUE(endsExactly(out, 16000, 8000));
}

TEST(SampleAligner, LittleEndianAByteInIsReadExactly) {
    auto bytes = voiceBytes(16000);
    bytes.insert(bytes.begin(), uint8_t(0x5A));
    SampleAligner a;
    const auto out = run(a, bytes);
    EXPECT_FALSE(a.bigEndian());
    EXPECT_EQ(a.offset(), 1);
    EXPECT_TRUE(endsExactly(out, 16000, 8000));
}

TEST(SampleAligner, QuietIsntJudgedForOrder) {
    SampleAligner a;
    run(a, std::vector<uint8_t>(32000, 0));   // 2 s of silence
    EXPECT_FALSE(a.orderDecided());
}

namespace {

struct Pair {
    int ours = -1, theirs = -1;
    explicit Pair(int type) { int sv[2]; EXPECT_EQ(::socketpair(AF_UNIX, type, 0, sv), 0); ours = sv[0]; theirs = sv[1]; }
    ~Pair() { if (theirs >= 0) ::close(theirs); }
};

std::string readFor(int fd, int ms) {
    std::string got;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 20) <= 0) continue;
        char b[512];
        const ssize_t n = ::read(fd, b, sizeof(b));
        if (n <= 0) break;
        got.append(b, size_t(n));
    }
    return got;
}

template <class F> bool soon(F f, int ms = 2000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) { if (f()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    return f();
}

void say(int fd, const std::string& s) { ASSERT_EQ(::write(fd, s.data(), s.size()), ssize_t(s.size())); }

}  // namespace

TEST(Gateway, HandshakeVoiceAndGoodbye) {
    Pair control(SOCK_STREAM), voice(SOCK_SEQPACKET);
    std::atomic<int> voice_opens{0}, ended{0};
    std::atomic<size_t> got{0};
    std::atomic<bool> button{false};
    int control_fd = control.ours, voice_fd = voice.ours;
    Gateway gw({
        [&] { return std::exchange(control_fd, -1); },
        [&] { ++voice_opens; return std::exchange(voice_fd, -1); },
        [&](const Event& e) { if (e.kind == Event::VoiceRecognition && e.value) button = true; },
        [&](std::span<const int16_t> s) { got += s.size(); },
        [] {},
        [&] { ++ended; },
    });
    ASSERT_TRUE(gw.start());
    // The handshake, as the T13 does it.
    say(control.theirs, "AT+BRSF=671\r");
    EXPECT_NE(readFor(control.theirs, 200).find("+BRSF:"), std::string::npos);
    say(control.theirs, "AT+CIND=?\r");
    (void)readFor(control.theirs, 100);
    say(control.theirs, "AT+CIND?\r");
    (void)readFor(control.theirs, 100);
    say(control.theirs, "AT+CMER=3,0,0,1\r");
    (void)readFor(control.theirs, 100);
    ASSERT_TRUE(soon([&] { return gw.connected(); }));

    // Not recording: no voice link.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(voice_opens.load(), 0);
    gw.wantVoice(true);
    ASSERT_TRUE(soon([&] { return voice_opens.load() == 1; }));
    const auto bytes = voiceBytes(2400);   // 100 packets of 48 (given out a window, 0.1 s, at a time)
    for (size_t i = 0; i < bytes.size(); i += 48) ASSERT_EQ(::send(voice.theirs, bytes.data() + i, 48, 0), 48);
    ASSERT_TRUE(soon([&] { return got.load() >= 1500; }));

    // Its button: voice recognition on; and ours back to it.
    say(control.theirs, "AT+BVRA=1\r");
    ASSERT_TRUE(soon([&] { return button.load(); }));
    (void)readFor(control.theirs, 100);
    gw.voiceRecognition(false);
    EXPECT_NE(readFor(control.theirs, 300).find("+BVRA: 0"), std::string::npos);

    // Recording ends: the voice link closes.
    gw.wantVoice(false);
    char b[8];
    pollfd p{voice.theirs, POLLIN, 0};
    ASSERT_TRUE(soon([&] { return ::poll(&p, 1, 0) > 0 && ::recv(voice.theirs, b, sizeof(b), MSG_DONTWAIT) == 0; }));

    // The headset goes.
    ::close(control.theirs);
    control.theirs = -1;
    ASSERT_TRUE(soon([&] { return ended.load() == 1; }));
    EXPECT_FALSE(gw.connected());
    gw.stop();
}

TEST(Gateway, NoChannelEnds) {
    std::atomic<int> ended{0};
    Gateway gw({[] { return -1; }, {}, {}, {}, {}, [&] { ++ended; }});
    ASSERT_TRUE(gw.start());
    ASSERT_TRUE(soon([&] { return ended.load() == 1; }));
    gw.stop();
}

// Headphones without a microphone: it ends by itself, and leaves nothing open. (Two
// descriptors were, each time they connected.)
TEST(HfpGateway, OneThatEndsByItselfLeavesNothingOpen) {
    const auto next = [] { const int fd = ::dup(0); ::close(fd); return fd; };   // (the lowest free)
    const int before = next();
    for (int i = 0; i < 3; ++i) {
        std::atomic<bool> ended{false};
        Gateway g({[] { return -1; }, {}, {}, {}, {}, [&] { ended = true; }});
        ASSERT_TRUE(g.start());
        while (!ended) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        g.stop();
    }
    EXPECT_EQ(before, next());
}
