// What a headset sends over the radio is taken apart in the desktop server itself (section 20 of
// the roadmap): whatever comes, nothing is read past its end, nothing grows, and what's said of it
// is within its range. Random bytes, and good messages with some bytes changed. Meant for the
// sanitizers too (scripts/sanitize-tests.sh).
#include "xserver/avdtp.h"
#include "xserver/avrcp.h"
#include "xserver/hfp_ag.h"
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <vector>

using namespace fbx::xserver;

namespace {

using Bytes = std::vector<uint8_t>;

struct Junk {
    std::mt19937 rng{20261228};      // (the same each time: a failure can be looked at)
    size_t upTo(size_t n) { return rng() % (n + 1); }
    Bytes bytes(size_t most) {
        Bytes b(upTo(most));
        for (auto& c : b) c = static_cast<uint8_t>(rng());
        return b;
    }
    // A good one, up to four bytes changed, and sometimes cut short. (Of its very size: reading
    // on past it is seen.)
    Bytes spoiled(const Bytes& good) {
        Bytes b(good.begin(), good.end() - static_cast<std::ptrdiff_t>(rng() % 3 == 0 ? upTo(good.size()) : 0));
        for (size_t i = upTo(4); i > 0 && !b.empty(); --i) b[rng() % b.size()] = static_cast<uint8_t>(rng());
        return b;
    }
};

}  // namespace

TEST(HeadsetJunk, VolumeAndKeys) {
    Junk j;
    const std::vector<Bytes> good{
        {0x02, 0x11, 0x0E, 0x0C, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x04, 0x03, 0x02, 0x01, 0x0D},   // it has the volume event
        {0x12, 0x11, 0x0E, 0x09, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x40},                     // our volume taken
        {0x22, 0x11, 0x0E, 0x0D, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x02, 0x0D, 0x30},               // its volume changed
        {0x30, 0x11, 0x0E, 0x00, 0x48, 0x7C, 0x41, 0x00},                                                         // its key
        {0x40, 0x11, 0x0E, 0x01, 0xFF, 0x30, 0x07, 0xFF},                                                         // what are you?
    };
    for (int round = 0; round < 300; ++round) {
        avrcp::Remote r;
        (void)r.setVolume(static_cast<int>(j.upTo(100)));
        (void)r.start();
        for (int i = 0; i < 100; ++i) {
            const Bytes p = j.rng() % 4 == 0 ? j.bytes(40) : j.spoiled(good[j.rng() % good.size()]);
            const auto back = r.feed(p);
            ASSERT_LE(back.size(), 2u);
            for (const auto& b : back) ASSERT_LE(b.size(), p.size() + 32);
            for (const auto& e : r.takeEvents()) {
                if (e.kind == avrcp::Event::Volume) { ASSERT_GE(e.value, 0); ASSERT_LE(e.value, 100); }
                if (e.kind == avrcp::Event::Key) { ASSERT_GE(e.value, 0); ASSERT_LE(e.value, 0x7F); }
            }
            for (const auto& b : r.setVolume(static_cast<int>(j.upTo(100)))) ASSERT_LE(b.back(), 127);
        }
    }
}

TEST(HeadsetJunk, HandsFree) {
    Junk j;
    const std::vector<std::string> good{"AT+BRSF=959\r", "AT+CIND=?\r", "AT+CMER=3,0,0,1\r", "AT+VGS=9\r", "AT+BVRA=1\r",
                                        "AT+IPHONEACCEV=2,1,7,2,0\r", "AT+BIEV=2,85\r", "AT+BIEV=2,900000\r", "AT+VGM=99\r"};
    for (int round = 0; round < 300; ++round) {
        hfp::AudioGateway ag;
        for (int i = 0; i < 100; ++i) {
            const std::string& g = good[j.rng() % good.size()];
            const Bytes b = j.rng() % 4 == 0 ? j.bytes(700) : j.spoiled(Bytes(g.begin(), g.end()));
            const std::string back = ag.feed(std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
            ASSERT_LE(back.size(), 200 * (b.size() + 1));
            for (const auto& e : ag.takeEvents()) {
                ASSERT_GE(e.value, 0);
                if (e.kind == hfp::Event::SpeakerGain || e.kind == hfp::Event::MicGain) ASSERT_LE(e.value, 15);
                if (e.kind == hfp::Event::Battery) ASSERT_LE(e.value, 100);
            }
        }
    }
    for (int i = 0; i < 20000; ++i) {
        const Bytes b = j.bytes(60);
        const int c = hfp::rfcommChannel(b.data(), b.size());
        ASSERT_TRUE(c >= 0 && c <= 255);
    }
}

TEST(HeadsetJunk, TheStreamsSetup) {
    Junk j;
    const Bytes good{0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xFF, 0xFF, 0x02, 0x35, 0x08, 0x00};
    int chosen = 0;
    for (int i = 0; i < 50000; ++i) {
        const Bytes b = j.rng() % 4 == 0 ? j.bytes(60) : j.spoiled(good);
        if (const auto h = avdtp::parse(b)) ASSERT_LE(h->params.size(), b.size());
        ASSERT_LE(avdtp::parseDiscover(b).size(), b.size() / 2);
        const auto caps = avdtp::parseCapabilities(b);
        if (!caps.sbc) continue;
        if (const auto c = avdtp::choose(*caps.sbc)) {
            ++chosen;
            ASSERT_TRUE(c->config.valid());
            ASSERT_GE(c->config.bitpool, caps.sbc->min_bitpool);
            ASSERT_LE(c->config.bitpool, caps.sbc->max_bitpool);
        }
    }
    EXPECT_GT(chosen, 1000);      // (else it's only refusals that were tried)
}
