// Transport-level tests for IpcSocket over SOCK_SEQPACKET.
//
// The XBus/compositor transport is AF_UNIX SOCK_SEQPACKET (see IpcSocket::connect
// and the compositor's master socket). SEQPACKET preserves message boundaries:
// each recvmsg returns exactly one sent datagram. That property is what makes the
// old SOCK_STREAM failure modes — coalesced reads and frames split across reads —
// structurally impossible on the live transport. These tests pin that guarantee
// down, plus the one real SEQPACKET edge: an oversized datagram is truncated by
// the kernel rather than split, and the receiver must tolerate it (no crash, no
// error that would be read as a disconnect).

#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"
#include "shared/protocol.h"

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <vector>
#include <cerrno>
#include <chrono>
#include <atomic>
#include <map>
#include <poll.h>
#include <thread>

using fbx::xserver::IpcSocket;
using fbx::xserver::UniqueFd;
using fbx::shared::XBusMessage;

namespace {
// A connected pair of non-blocking SEQPACKET endpoints wrapped as IpcSockets.
// Non-blocking so that a read with no data pending returns EAGAIN instead of
// hanging the test (data we send is available immediately on the loopback pair).
struct SeqPair {
    int sv[2]{-1, -1};
    IpcSocket a, b;
    SeqPair() : sv{}, a(makePair()), b(UniqueFd(sv[1])) {}
    UniqueFd makePair() {
        socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
        fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
        fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL, 0) | O_NONBLOCK);
        return UniqueFd(sv[0]);
    }
};
}  // namespace

TEST(IpcTransportTest, MessageRoundTrips) {
    SeqPair p;
    XBusMessage sent{};
    sent.transaction_id_ = 42;
    sent.opcode_ = 7;
    std::span<const uint8_t> s(reinterpret_cast<const uint8_t*>(&sent), sizeof(sent));
    ASSERT_TRUE(p.a.sendMessage(s).has_value());

    auto r = p.b.receiveMessage();
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->first.size(), sizeof(XBusMessage));
    const auto* got = reinterpret_cast<const XBusMessage*>(r->first.data());
    EXPECT_EQ(got->magic_, fbx::shared::XBUS_MAGIC);
    EXPECT_EQ(got->transaction_id_, 42u);
    EXPECT_EQ(got->opcode_, 7u);
}

TEST(IpcTransportTest, BoundariesPreservedAcrossReads) {
    // Two back-to-back sends must arrive as two separate reads of exactly one
    // message each — never coalesced into a single 600-byte read. This is the
    // SEQPACKET guarantee that eliminates the coalescing/partial-frame edges. If
    // the transport ever regressed to SOCK_STREAM, this test would fail.
    SeqPair p;
    std::vector<uint8_t> m1(sizeof(XBusMessage), 0), m2(sizeof(XBusMessage), 0);
    std::memcpy(m1.data(), "AAAA", 4);
    std::memcpy(m2.data(), "BBBB", 4);
    ASSERT_TRUE(p.a.sendMessage(m1).has_value());
    ASSERT_TRUE(p.a.sendMessage(m2).has_value());

    auto r1 = p.b.receiveMessage();
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->first.size(), sizeof(XBusMessage));  // exactly one message, not two

    auto r2 = p.b.receiveMessage();
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2->first.size(), sizeof(XBusMessage));
}

TEST(IpcTransportTest, ManyMessagesEachArriveSeparately) {
    // The anti-coalescing guarantee at scale: N back-to-back sends yield N reads
    // of exactly one message each. Every message is delimited by MSG_EOR in
    // sendMessage; without it FreeBSD's SEQPACKET coalesces them into one read
    // and this fails (which is exactly the bug that made XBus replies vanish).
    SeqPair p;
    constexpr int kN = 5;
    for (int i = 0; i < kN; ++i) {
        std::vector<uint8_t> m(sizeof(XBusMessage), 0);
        m[0] = static_cast<uint8_t>(i);
        ASSERT_TRUE(p.a.sendMessage(m).has_value());
    }
    for (int i = 0; i < kN; ++i) {
        auto r = p.b.receiveMessage();
        ASSERT_TRUE(r.has_value()) << "message " << i << " missing (coalesced?)";
        EXPECT_EQ(r->first.size(), sizeof(XBusMessage));
        EXPECT_EQ(r->first[0], static_cast<uint8_t>(i));  // in-order, one per read
    }
    EXPECT_FALSE(p.b.receiveMessage().has_value());  // exactly kN, no more
}

TEST(IpcTransportTest, FileDescriptorTravelsWithMessage) {
    // SCM_RIGHTS fd passing still works and stays attached to its datagram.
    SeqPair p;
    int devnull = ::open("/dev/null", 0);
    ASSERT_GE(devnull, 0);
    std::vector<uint8_t> m(sizeof(XBusMessage), 0);
    ASSERT_TRUE(p.a.sendMessage(m, devnull).has_value());
    ::close(devnull);

    auto r = p.b.receiveMessage();
    ASSERT_TRUE(r.has_value());
    EXPECT_GE(r->second.get(), 0);  // a valid fd was received
}

// A reader that falls behind: the kernel may take only the first part of a message, and
// the next was then joined to it (one wrong message instead of two). Each message that
// was taken must arrive whole, alone and in order; one that wasn't is refused (EAGAIN).
// The reader may find a message's first part before its rest was sent: it waits for it.
static void slowReader(size_t size) {
    SeqPair p;
    constexpr uint32_t kCount = 20000;
    std::vector<uint32_t> taken, got;
    std::map<size_t, int> sizes;
    std::thread reader([&] {
        for (int n = 0;; ++n) {
            if (n % 50 == 0) std::this_thread::sleep_for(std::chrono::microseconds(300));
            pollfd f{p.sv[1], POLLIN, 0};
            if (::poll(&f, 1, 1000) <= 0) break;
            auto got_one = p.b.receiveMessage();   // (as the desktop and apps read)
            if (!got_one) {
                if (got_one.error() == std::errc::resource_unavailable_try_again) continue;   // only a part yet
                break;
            }
            const auto& buf = got_one->first;
            const size_t r = buf.size();
            ++sizes[r];
            if (r != size) continue;
            uint32_t id = 0, last = 0;
            std::memcpy(&id, buf.data(), 4);
            std::memcpy(&last, buf.data() + size - 4, 4);
            if (id == last) got.push_back(id);
        }
    });
    std::vector<uint8_t> m(size);
    for (uint32_t i = 0; i < kCount; ++i) {
        std::memcpy(m.data(), &i, 4);
        std::memcpy(m.data() + size - 4, &i, 4);
        const auto r = p.a.sendMessage(m);
        if (r) { taken.push_back(i); continue; }
        ASSERT_EQ(r.error().value(), EAGAIN) << r.error().message();   // refused, as when it's full
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    for (int i = 0; i < 100 && !p.a.flushUnsent(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    reader.join();
    EXPECT_EQ(sizes.size(), 1u) << "messages of " << sizes.rbegin()->first << " bytes among those of " << size;
    EXPECT_EQ(got, taken);
    EXPECT_LT(taken.size(), kCount);   // (the reader did fall behind)
}

TEST(IpcTransportTest, ASlowReaderGetsWholeInputMessages) { slowReader(sizeof(fbx::shared::InputMessage)); }
TEST(IpcTransportTest, ASlowReaderGetsWholeRenderMessages) { slowReader(sizeof(fbx::shared::RenderMessage)); }
TEST(IpcTransportTest, ASlowReaderGetsWholeXBusMessages) { slowReader(sizeof(XBusMessage)); }
TEST(IpcTransportTest, ASlowReaderGetsWholeMessagesOf340Bytes) { slowReader(340); }

// Threads that send on one socket at once (the desktop sends from several), to a slow reader:
// no message is mixed with another, even when the kernel takes only part of one.
TEST(IpcTransportTest, ThreadsSendingTogetherDontMix) {
    int sv[2]; ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
    IpcSocket a{UniqueFd(sv[0])};
    IpcSocket rx{UniqueFd(sv[1])};
    constexpr size_t kSize = 300; constexpr int kThreads = 4, kEach = 5000;
    std::atomic<int> taken{0};
    int got = 0, bad = 0;
    std::thread reader([&] {
        std::vector<uint8_t> b(4096);
        for (int n = 0;; ++n) {
            if (n % 40 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
            pollfd f{sv[1], POLLIN, 0};
            if (::poll(&f, 1, 1000) <= 0) break;
            auto g = rx.receiveMessage();
            if (!g) { if (g.error() == std::errc::resource_unavailable_try_again) continue; break; }
            b = g->first;
            const ssize_t r = static_cast<ssize_t>(b.size());
            bool same = static_cast<size_t>(r) == kSize;
            for (size_t i = 1; same && i < kSize; ++i) same = b[i] == b[0];
            if (same) ++got; else ++bad;
        }
    });
    std::vector<std::thread> senders;
    for (int t = 0; t < kThreads; ++t)
        senders.emplace_back([&, t] {
            std::vector<uint8_t> m(kSize, static_cast<uint8_t>(t + 1));
            for (int i = 0; i < kEach; ++i) {
                if (a.sendMessage(m)) ++taken;
                else std::this_thread::sleep_for(std::chrono::microseconds(100));
                if (i % 7 == 0) (void)a.flushUnsent();
            }
        });
    for (auto& s : senders) s.join();
    for (int i = 0; i < 200 && !a.flushUnsent(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    reader.join();
    EXPECT_EQ(bad, 0);
    EXPECT_EQ(got, taken.load());
}

// A window that reads nothing for a while: the mouse's moves fill its queue, and what's typed
// after them still comes, in order, with the last place the mouse went to.
TEST(IpcTransportTest, WhatsTypedWaitsForABusyWindow) {
    using fbx::shared::InputEventType;
    using fbx::shared::InputMessage;
    int sv[2]; ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
    IpcSocket a{UniqueFd(sv[0])}, rx{UniqueFd(sv[1])};
    const auto put = [&](InputEventType type, int x, int y) {
        InputMessage m{};
        m.type_ = type, m.value_a_ = x, m.value_b_ = y;
        return a.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, type == InputEventType::MouseMove);
    };
    for (int i = 1; i <= 20000; ++i) ASSERT_TRUE(put(InputEventType::MouseMove, i, 0));
    ASSERT_TRUE(a.hasUnsent());
    for (int k = 1; k <= 300; ++k) ASSERT_TRUE(put(InputEventType::KeyPress, k, 1));
    for (int i = 1; i <= 500; ++i) ASSERT_TRUE(put(InputEventType::MouseMove, 30000 + i, 0));
    // (Anything else is refused meanwhile, not put before them.)
    InputMessage other{};
    EXPECT_FALSE(a.sendMessage({reinterpret_cast<const uint8_t*>(&other), sizeof(other)}));
    std::vector<int> keys;
    int place = 0, before_keys = 0, moves_after = 0;
    for (int idle = 0; idle < 2;) {
        const auto got = rx.receiveMessage();
        if (!got) { ++idle; (void)a.flushUnsent(); continue; }
        idle = 0;
        ASSERT_EQ(got->first.size(), sizeof(InputMessage));
        InputMessage m;
        std::memcpy(&m, got->first.data(), sizeof(m));
        if (m.type_ == InputEventType::KeyPress) { if (keys.empty()) before_keys = place; keys.push_back(m.value_a_); continue; }
        EXPECT_GT(m.value_a_, place);
        place = m.value_a_;
        if (!keys.empty()) ++moves_after;
    }
    ASSERT_EQ(keys.size(), 300u);
    for (int k = 0; k < 300; ++k) EXPECT_EQ(keys[k], k + 1);
    EXPECT_EQ(before_keys, 20000);
    EXPECT_EQ(place, 30500);
    EXPECT_EQ(moves_after, 1);
    EXPECT_FALSE(a.hasUnsent());
}

// Answers with a file each, to a window that's too busy to read: they all come, each with its own.
TEST(IpcTransportTest, FilesWaitForABusyWindowToo) {
    int sv[2]; ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
    IpcSocket a{UniqueFd(sv[0])}, rx{UniqueFd(sv[1])};
    const int before = open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(before, 0);
    close(before);
    constexpr uint32_t kCount = 400;   // (the kernel holds about 190)
    for (uint32_t i = 0; i < kCount; ++i) {
        int p[2]; ASSERT_EQ(0, pipe2(p, O_CLOEXEC));
        ASSERT_EQ(ssize_t{4}, write(p[1], &i, 4));
        close(p[1]);
        XBusMessage m{};
        m.transaction_id_ = i;
        EXPECT_TRUE(a.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, false, i % 2 ? p[0] : -1)) << i;
        close(p[0]);
    }
    ASSERT_TRUE(a.hasUnsent());
    uint32_t next = 0;
    for (int idle = 0; idle < 2;) {
        const auto got = rx.receiveMessage();
        if (!got) { ++idle; (void)a.flushUnsent(); continue; }
        idle = 0;
        ASSERT_EQ(got->first.size(), sizeof(XBusMessage));
        XBusMessage m;
        std::memcpy(&m, got->first.data(), sizeof(m));
        EXPECT_EQ(m.transaction_id_, next);
        ASSERT_EQ(got->second.isValid(), next % 2 == 1) << next;
        uint32_t said = 0;
        if (next % 2) { EXPECT_EQ(ssize_t{4}, read(got->second.get(), &said, 4)); EXPECT_EQ(said, next); }
        ++next;
    }
    EXPECT_EQ(next, kCount);
    const int after = open("/dev/null", O_RDONLY | O_CLOEXEC);
    EXPECT_EQ(after, before) << "descriptors left open";
    close(after);
}
