// A2dpSource against a sink played by this test over socketpairs: the AVDTP set-up
// (as a QCY-T13 answered it), PCM in → RTP/SBC packets out, the sink suspending and
// resuming, its own commands answered, resampling, and a clean close.
#include "xserver/a2dp_source.h"

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

using namespace fbx::xserver;
using namespace std::chrono_literals;

namespace {

struct FakeSink {
    std::mutex m;
    std::condition_variable cv;
    std::vector<int> ours;              // the sink's ends: [0] signalling, [1] media
    std::vector<int> theirs;
    std::atomic<bool> refuse_config{false};
    std::vector<avdtp::Signal> heard;   // commands, in order
    std::thread thread;
    std::atomic<bool> done{false};

    int open() {
        int sv[2];
        // Datagrams, as L2CAP keeps them: FreeBSD's SEQPACKET socketpair hands a reader
        // that's behind several packets in one read, which looked like garbled sound.
        if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return -1;
        // Room for a whole second of packets (about 32 KB): the tests write a second
        // at once, and the source drops what a full socket can't take, as it should.
        // A slow machine reading behind must not look like lost sound.
        for (const int fd : sv) {
            const int room = 256 * 1024;
            (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
        }
        std::lock_guard lk(m);
        ours.push_back(sv[0]);
        theirs.push_back(sv[1]);
        cv.notify_all();
        return sv[1];
    }
    int fd(size_t i) {
        std::unique_lock lk(m);
        cv.wait_for(lk, 3s, [&] { return ours.size() > i; });
        return ours.size() > i ? ours[i] : -1;
    }
    void serve() {
        thread = std::thread([this] {
            const int s = fd(0);
            if (s < 0) return;
            while (!done) {
                pollfd p{s, POLLIN, 0};
                if (::poll(&p, 1, 100) <= 0) continue;
                uint8_t b[512];
                const ssize_t n = ::recv(s, b, sizeof(b), 0);
                if (n <= 0) return;
                const auto h = avdtp::parse(std::span<const uint8_t>(b, size_t(n)));
                if (!h || h->type != avdtp::MessageType::Command) continue;
                { std::lock_guard lk(m); heard.push_back(h->signal); cv.notify_all(); }
                avdtp::Packet r;
                const auto accept = [&](std::vector<uint8_t> params = {}) {
                    r = avdtp::message(h->label, avdtp::MessageType::Accept, h->signal, params);
                };
                switch (h->signal) {
                case avdtp::Signal::Discover: accept({0x04, 0x08, 0x08, 0x08}); break;
                case avdtp::Signal::GetCapabilities:
                    accept({0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xff, 0xff, 0x02, 0x26, 0x04, 0x02, 0x02, 0x00});
                    break;
                case avdtp::Signal::SetConfiguration:
                    if (refuse_config) { const uint8_t e[] = {0x07, 0x29}; r = avdtp::message(h->label, avdtp::MessageType::Reject, h->signal, e); }
                    else accept();
                    break;
                default: accept(); break;
                }
                (void)::send(s, r.data(), r.size(), MSG_NOSIGNAL);
            }
        });
    }
    bool heardSignal(avdtp::Signal sig, std::chrono::milliseconds wait = 3s) {
        std::unique_lock lk(m);
        return cv.wait_for(lk, wait, [&] { return std::find(heard.begin(), heard.end(), sig) != heard.end(); });
    }
    // Send the source a command as the sink; its answer comes back (read by the
    // serve thread, which just ignores answers).
    void command(avdtp::Signal sig, uint8_t label) {
        const auto c = avdtp::seidCommand(label, sig, 1);
        (void)::send(fd(0), c.data(), c.size(), MSG_NOSIGNAL);
    }
    ~FakeSink() {
        done = true;
        if (thread.joinable()) thread.join();
        for (int f : ours) ::close(f);
    }
};

struct Media {
    int packets = 0, frames = 0;
    uint16_t first_seq = 0, last_seq = 0;
    uint32_t last_ts = 0;
    bool frames_ok = true;
};
// What comes in `for_how_long`; or, given `quiet`, until nothing has come for that long
// once something has (then `for_how_long` is only the limit): a stream paced in real time
// takes longer than its length when the machine is busy (a parallel test run: 299 frames
// of 344 came in a fixed 1.5 s).
Media readMedia(int fd, std::chrono::milliseconds for_how_long, std::chrono::milliseconds quiet = {}) {
    Media m;
    const auto end = std::chrono::steady_clock::now() + for_how_long;
    auto last = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < end) {
        if (quiet.count() && m.packets && std::chrono::steady_clock::now() - last > quiet) break;
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 20) <= 0) continue;
        last = std::chrono::steady_clock::now();
        uint8_t b[2048];
        const ssize_t n = ::recv(fd, b, sizeof(b), 0);
        if (n < 13) continue;
        const uint16_t seq = uint16_t(b[2] << 8 | b[3]);
        if (m.packets == 0) m.first_seq = seq;
        m.last_seq = seq;
        m.last_ts = uint32_t(b[4]) << 24 | uint32_t(b[5]) << 16 | uint32_t(b[6]) << 8 | b[7];
        const int count = b[12] & 0x0F;
        m.frames += count;
        // Each frame starts with the sync word, 89 bytes apart (44.1, joint, 38).
        for (int f = 0; f < count; ++f) if (13 + f * 89 >= n || b[13 + f * 89] != 0x9C) m.frames_ok = false;
        if (b[0] != 0x80 || b[1] != 0x60) m.frames_ok = false;
        ++m.packets;
    }
    return m;
}

void writeTone(int fd, uint32_t rate, double seconds) {
    const size_t n = size_t(rate * seconds);
    std::vector<int16_t> pcm(n * 2);
    for (size_t i = 0; i < n; ++i) pcm[2 * i] = pcm[2 * i + 1] = int16_t(8000 * std::sin(2 * M_PI * 440.0 * double(i) / rate));
    const auto* p = reinterpret_cast<const uint8_t*>(pcm.data());
    size_t off = 0, total = pcm.size() * 2;
    while (off < total) {
        const ssize_t w = ::write(fd, p + off, std::min<size_t>(4096, total - off));
        if (w > 0) off += size_t(w);
        else std::this_thread::sleep_for(2ms);       // (a full socket: as the mixer, it waits)
    }
}

}  // namespace

TEST(A2dpSource, StreamsSuspendsResumesCloses) {
    FakeSink sink;
    sink.serve();
    std::vector<A2dpSource::State> states;
    std::mutex sm;
    A2dpSource src({[&] { return sink.open(); }, [](int) { return size_t(672); },
                    [&](A2dpSource::State s, const std::string&) { std::lock_guard lk(sm); states.push_back(s); }});
    ASSERT_TRUE(src.start(44100));
    ASSERT_TRUE(sink.heardSignal(avdtp::Signal::Start));
    for (int i = 0; i < 100 && src.state() != A2dpSource::State::Streaming; ++i) std::this_thread::sleep_for(10ms);
    ASSERT_EQ(src.state(), A2dpSource::State::Streaming);
    EXPECT_EQ(src.config().bitpool, 38);
    const int media = sink.fd(1);
    ASSERT_GE(media, 0);

    std::thread writer([&] { writeTone(src.pcmFd(), 44100, 1.0); });
    const Media m = readMedia(media, 8000ms, 1000ms);
    writer.join();
    EXPECT_TRUE(m.frames_ok);
    // 1 s at 44.1 kHz is 344 frames of 128; whole packets of 7 only (49 of them).
    EXPECT_EQ(m.frames, 343);
    EXPECT_EQ(m.packets, 49);
    EXPECT_EQ(uint16_t(m.last_seq - m.first_seq), 48);
    EXPECT_EQ(m.last_ts, 48u * 7 * 128);

    // The sink suspends: what's written meanwhile is dropped; it resumes.
    sink.command(avdtp::Signal::Suspend, 9);
    for (int i = 0; i < 100 && src.state() != A2dpSource::State::Paused; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(src.state(), A2dpSource::State::Paused);
    writeTone(src.pcmFd(), 44100, 0.2);
    EXPECT_EQ(readMedia(media, 300ms).packets, 0);
    sink.command(avdtp::Signal::Start, 10);
    for (int i = 0; i < 100 && src.state() != A2dpSource::State::Streaming; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(src.state(), A2dpSource::State::Streaming);
    std::thread writer2([&] { writeTone(src.pcmFd(), 44100, 0.3); });
    EXPECT_GT(readMedia(media, 600ms).packets, 10);
    writer2.join();

    src.stop();
    EXPECT_TRUE(sink.heardSignal(avdtp::Signal::Close));
    EXPECT_EQ(src.state(), A2dpSource::State::Ended);
    std::lock_guard lk(sm);
    ASSERT_GE(states.size(), 4u);
    EXPECT_EQ(states.front(), A2dpSource::State::Streaming);
    EXPECT_EQ(states.back(), A2dpSource::State::Ended);
}

TEST(A2dpSource, Resamples48k) {
    FakeSink sink;
    sink.serve();
    A2dpSource src({[&] { return sink.open(); }, [](int) { return size_t(672); }, nullptr});
    ASSERT_TRUE(src.start(48000));                  // the mixer at 48 kHz; the sink takes 44.1
    for (int i = 0; i < 300 && src.state() != A2dpSource::State::Streaming; ++i) std::this_thread::sleep_for(10ms);
    ASSERT_EQ(src.state(), A2dpSource::State::Streaming);
    std::thread writer([&] { writeTone(src.pcmFd(), 48000, 1.0); });
    const Media m = readMedia(sink.fd(1), 8000ms, 1000ms);
    writer.join();
    EXPECT_TRUE(m.frames_ok);
    EXPECT_GE(m.frames, 336);                       // ≈ 44100 / 128 = 344, less what's left over
    EXPECT_LE(m.frames, 344);
}

TEST(A2dpSource, RefusedConfigurationEnds) {
    FakeSink sink;
    sink.refuse_config = true;
    sink.serve();
    std::atomic<int> ended{0};
    std::string why;
    A2dpSource src({[&] { return sink.open(); }, nullptr,
                    [&](A2dpSource::State s, const std::string& w) { if (s == A2dpSource::State::Ended) { why = w; ++ended; } }});
    ASSERT_TRUE(src.start(44100));
    for (int i = 0; i < 300 && !ended; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(ended.load(), 1);
    EXPECT_EQ(why, "the sink refused the configuration");
    EXPECT_FALSE(sink.heardSignal(avdtp::Signal::Open, 100ms));
    src.stop();
    EXPECT_EQ(ended.load(), 1);                     // said once
}

TEST(A2dpSource, NoChannel) {
    std::string why;
    A2dpSource src({[] { return -1; }, nullptr, [&](A2dpSource::State, const std::string& w) { why = w; }});
    ASSERT_TRUE(src.start(44100));
    for (int i = 0; i < 100 && src.state() != A2dpSource::State::Ended; ++i) std::this_thread::sleep_for(10ms);
    EXPECT_EQ(src.state(), A2dpSource::State::Ended);
    EXPECT_EQ(why, "no signalling channel");
    // Writing to it is harmless (no SIGPIPE) after it ended.
    const int16_t z[64] = {};
    (void)::write(src.pcmFd(), z, sizeof(z));
}
