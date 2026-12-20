// The A2DP source's pure parts: the SBC encoder (sbc.h) and AVDTP (avdtp.h).
// The encoder's output was checked against an independent decoder (ffmpeg's)
// when written: 47-68 dB SNR in every mode, unity gain, 73-sample delay. Here:
// frame layout and sizes, the CRC, scale factors, the bitpool spent exactly, a
// decode back (the spec's synthesis, below) for a tone; and AVDTP against what
// a QCY-T13 sent and took.
#include "xserver/avdtp.h"
#include "xserver/sbc.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <vector>

using namespace fbx::xserver;

namespace {

// A plain SBC decoder after the spec (8 subbands): to check the encoder's frames
// read back as what went in. Returns interleaved samples; nullopt on a bad frame.
struct Decoder {
    std::array<std::array<double, 160>, 2> v{};
    std::optional<std::vector<double>> frame(std::span<const uint8_t> f, size_t* used) {
        if (f.size() < 4 || f[0] != 0x9C) return std::nullopt;
        const int rate_i = f[1] >> 6, blocks = ((f[1] >> 4) & 3) * 4 + 4, mode = (f[1] >> 2) & 3;
        const int alloc = (f[1] >> 1) & 1;
        if (!(f[1] & 1)) return std::nullopt;                       // 8 subbands only
        sbc::Config c;
        c.rate = rate_i == 0 ? 16000 : rate_i == 1 ? 32000 : rate_i == 2 ? 44100 : 48000;
        c.blocks = blocks; c.mode = sbc::Mode(mode); c.allocation = sbc::Allocation(alloc); c.bitpool = f[2];
        const int nch = c.channels();
        if (f.size() < c.frameBytes()) return std::nullopt;
        *used = c.frameBytes();
        size_t pos = 32;
        auto get = [&](int n) { uint32_t v = 0; for (int i = 0; i < n; ++i, ++pos) v = v << 1 | ((f[pos / 8] >> (7 - pos % 8)) & 1); return v; };
        int join = 0;
        if (c.mode == sbc::Mode::JointStereo) join = int(get(8));
        int sf[2][8], bits[2][8] = {};
        for (int ch = 0; ch < nch; ++ch) for (int sb = 0; sb < 8; ++sb) sf[ch][sb] = int(get(4));
        // CRC check.
        std::vector<uint8_t> crc_in{f[1], f[2]};
        for (size_t i = 4; i < (pos + 7) / 8; ++i) crc_in.push_back(f[i]);
        if (sbc::detail::crc8(crc_in, 16 + pos - 32) != f[3]) return std::nullopt;
        if (nch == 2 && (c.mode == sbc::Mode::Stereo || c.mode == sbc::Mode::JointStereo)) sbc::detail::allocate(c, sf, 2, 0, bits);
        else for (int ch = 0; ch < nch; ++ch) sbc::detail::allocate(c, sf, 1, ch, bits);
        double s[16][2][8] = {};
        for (int blk = 0; blk < blocks; ++blk)
            for (int ch = 0; ch < nch; ++ch)
                for (int sb = 0; sb < 8; ++sb) {
                    if (!bits[ch][sb]) continue;
                    const double levels = std::ldexp(1.0, bits[ch][sb]) - 1;
                    s[blk][ch][sb] = std::ldexp(1.0, sf[ch][sb] + 1) * ((get(bits[ch][sb]) * 2.0 + 1.0) / levels - 1.0);
                }
        for (int blk = 0; blk < blocks; ++blk)
            for (int sb = 0; sb < 8; ++sb)
                if (join & (1 << (7 - sb))) {
                    const double m = s[blk][0][sb], d = s[blk][1][sb];
                    s[blk][0][sb] = m + d; s[blk][1][sb] = m - d;
                }
        // Synthesis.
        const auto& t = sbc::detail::tables();
        std::vector<double> out(size_t(blocks) * 8 * nch);
        for (int blk = 0; blk < blocks; ++blk)
            for (int ch = 0; ch < nch; ++ch) {
                auto& V = v[ch];
                for (int i = 159; i >= 16; --i) V[i] = V[i - 16];
                for (int k = 0; k < 16; ++k) {
                    double acc = 0;
                    for (int i = 0; i < 8; ++i) acc += std::cos((i + 0.5) * (k + 4) * M_PI / 8) * s[blk][ch][i];
                    V[k] = acc;
                }
                double U[80];
                for (int i = 0; i < 5; ++i)
                    for (int j = 0; j < 8; ++j) { U[i * 16 + j] = V[i * 32 + j]; U[i * 16 + 8 + j] = V[i * 32 + 24 + j]; }
                for (int j = 0; j < 8; ++j) {
                    double acc = 0;
                    for (int i = 0; i < 10; ++i) acc += U[j + 8 * i] * t.window[j + 8 * i] * 8.0;   // D = 8 C
                    out[size_t((blk * 8 + j) * nch + ch)] = acc;
                }
            }
        return out;
    }
};

std::vector<int16_t> tone(const sbc::Config& c, int frames) {
    const int nch = c.channels(), n = frames * c.samplesPerFrame();
    std::vector<int16_t> pcm(size_t(n) * nch);
    for (int i = 0; i < n; ++i) {
        const double t = double(i) / c.rate;
        pcm[size_t(i) * nch] = int16_t(12000 * std::sin(2 * M_PI * 440 * t) + 5000 * std::sin(2 * M_PI * 3100 * t));
        if (nch == 2) pcm[size_t(i) * nch + 1] = int16_t(0.8 * pcm[size_t(i) * nch] + 2000 * std::sin(2 * M_PI * 1000 * t));
    }
    return pcm;
}

// SNR (dB) of the decode against the input, best delay and gain (the filter bank's
// delay is 73 samples).
double roundTrip(const sbc::Config& c, int* delay_out = nullptr) {
    const int frames = 120, nch = c.channels(), spf = c.samplesPerFrame();
    const auto pcm = tone(c, frames);
    sbc::Encoder e(c);
    std::vector<uint8_t> bits;
    for (int f = 0; f < frames; ++f) {
        const size_t before = bits.size();
        e.encodeFrame(std::span<const int16_t>(pcm.data() + size_t(f) * spf * nch, size_t(spf) * nch), bits);
        EXPECT_EQ(bits.size() - before, c.frameBytes());
    }
    Decoder d;
    std::vector<double> out;
    for (size_t at = 0; at < bits.size();) {
        size_t used = 0;
        auto f = d.frame(std::span<const uint8_t>(bits).subspan(at), &used);
        if (!f) { ADD_FAILURE() << "bad frame at " << at; return 0; }
        out.insert(out.end(), f->begin(), f->end());
        at += used;
    }
    double best = -100;
    for (int delay = 0; delay < 200; ++delay) {
        double xy = 0, xx = 0;
        const size_t n = pcm.size() / nch - 600;
        for (size_t i = 300; i < n; ++i) for (int ch = 0; ch < nch; ++ch) {
            const double x = pcm[i * nch + ch], y = out[(i + delay) * nch + ch];
            xy += x * y; xx += x * x;
        }
        const double g = xy / xx;
        double sig = 0, err = 0;
        for (size_t i = 300; i < n; ++i) for (int ch = 0; ch < nch; ++ch) {
            const double x = pcm[i * nch + ch] * g, y = out[(i + delay) * nch + ch];
            sig += x * x; err += (x - y) * (x - y);
        }
        const double snr = 10 * std::log10(sig / err);
        if (snr > best) { best = snr; if (delay_out) *delay_out = delay; }
    }
    return best;
}

}  // namespace

TEST(Sbc, FrameSizes) {
    sbc::Config c;                                   // 44.1 kHz, 16 blocks, joint, 53
    EXPECT_EQ(c.frameBytes(), 119u);
    c.bitpool = 38;                                  // the QCY-T13's top
    EXPECT_EQ(c.frameBytes(), 89u);
    c.mode = sbc::Mode::Stereo;
    EXPECT_EQ(c.frameBytes(), 88u);
    c.mode = sbc::Mode::Mono; c.bitpool = 31;
    EXPECT_EQ(c.frameBytes(), 4u + 4 + 62);
    c.mode = sbc::Mode::DualChannel; c.bitpool = 31; c.blocks = 8;
    EXPECT_EQ(c.frameBytes(), 4u + 8 + 62);
    EXPECT_TRUE(c.valid());
    c.bitpool = 129;
    EXPECT_FALSE(c.valid());                         // over 16 × 8 per channel
    c = sbc::Config{}; c.rate = 22050;
    EXPECT_FALSE(c.valid());
}

TEST(Sbc, HeaderAndSilence) {
    sbc::Config c;
    c.bitpool = 38;
    sbc::Encoder e(c);
    std::vector<int16_t> silence(size_t(c.samplesPerFrame()) * 2, 0);
    std::vector<uint8_t> out;
    e.encodeFrame(silence, out);
    ASSERT_EQ(out.size(), 89u);
    EXPECT_EQ(out[0], 0x9C);
    EXPECT_EQ(out[1], (2 << 6) | (3 << 4) | (3 << 2) | (0 << 1) | 1);   // 44.1, 16 blocks, joint, loudness, 8 subbands
    EXPECT_EQ(out[2], 38);
    for (size_t i = 5; i < 13; ++i) EXPECT_EQ(out[i], 0) << i;        // every scale factor 0
    size_t used = 0;
    EXPECT_TRUE(Decoder{}.frame(out, &used));                          // CRC right
    out[6] ^= 0x10;
    EXPECT_FALSE(Decoder{}.frame(out, &used));                         // and checked
}

TEST(Sbc, RoundTrip) {
    struct Case { int rate, blocks; sbc::Mode mode; sbc::Allocation alloc; int pool; double min_snr; };
    const Case cases[] = {
        {44100, 16, sbc::Mode::JointStereo, sbc::Allocation::Loudness, 53, 45},
        {44100, 16, sbc::Mode::JointStereo, sbc::Allocation::Loudness, 38, 35},
        {48000, 16, sbc::Mode::Stereo, sbc::Allocation::Loudness, 51, 45},
        {32000, 8, sbc::Mode::DualChannel, sbc::Allocation::Snr, 32, 40},
        {16000, 12, sbc::Mode::Mono, sbc::Allocation::Snr, 26, 35},
        {48000, 4, sbc::Mode::JointStereo, sbc::Allocation::Snr, 35, 30},
    };
    for (const auto& k : cases) {
        sbc::Config c;
        c.rate = k.rate; c.blocks = k.blocks; c.mode = k.mode; c.allocation = k.alloc; c.bitpool = k.pool;
        int delay = 0;
        const double snr = roundTrip(c, &delay);
        EXPECT_GT(snr, k.min_snr) << k.rate << " " << k.blocks << " mode " << int(k.mode) << " pool " << k.pool;
        EXPECT_EQ(delay, 73);
    }
}

// ── AVDTP ────────────────────────────────────────────────────────────────────

TEST(Avdtp, Messages) {
    EXPECT_EQ(avdtp::command(0, avdtp::Signal::Discover), (avdtp::Packet{0x00, 0x01}));
    EXPECT_EQ(avdtp::seidCommand(1, avdtp::Signal::GetCapabilities, 1), (avdtp::Packet{0x10, 0x02, 0x04}));
    EXPECT_EQ(avdtp::seidCommand(4, avdtp::Signal::Start, 1), (avdtp::Packet{0x40, 0x07, 0x04}));
    const uint8_t accept[] = {0x22, 0x03};
    auto h = avdtp::parse(accept);
    ASSERT_TRUE(h);
    EXPECT_EQ(h->label, 2);
    EXPECT_EQ(h->type, avdtp::MessageType::Accept);
    EXPECT_EQ(h->signal, avdtp::Signal::SetConfiguration);
    const uint8_t start_of_many[] = {0x24, 0x03, 0x01};      // a fragmented message's first packet
    EXPECT_FALSE(avdtp::parse(start_of_many));
    const uint8_t one[] = {0x22};
    EXPECT_FALSE(avdtp::parse(one));
}

// What a QCY-T13 said, and what it took (2026-12-20).
TEST(Avdtp, QcyT13) {
    const uint8_t discover[] = {0x04, 0x08, 0x08, 0x08};
    const auto eps = avdtp::parseDiscover(discover);
    ASSERT_EQ(eps.size(), 2u);
    EXPECT_EQ(eps[0].seid, 1); EXPECT_TRUE(eps[0].sink); EXPECT_FALSE(eps[0].in_use); EXPECT_EQ(eps[0].media_type, 0);
    EXPECT_EQ(eps[1].seid, 2);
    const uint8_t caps[] = {0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0xff, 0xff, 0x02, 0x26, 0x04, 0x02, 0x02, 0x00};
    const auto c = avdtp::parseCapabilities(caps);
    ASSERT_TRUE(c.sbc);
    EXPECT_EQ(c.sbc->rates, 0xF0);
    EXPECT_EQ(c.sbc->modes, 0x0F);
    EXPECT_EQ(c.sbc->max_bitpool, 38);
    EXPECT_FALSE(c.delay_reporting);                // (0x04 0x02 0x02 0x00: content protection)
    const auto ch = avdtp::choose(*c.sbc);
    ASSERT_TRUE(ch);
    EXPECT_EQ(ch->config.rate, 44100);
    EXPECT_EQ(ch->config.mode, sbc::Mode::JointStereo);
    EXPECT_EQ(ch->config.blocks, 16);
    EXPECT_EQ(ch->config.bitpool, 38);
    EXPECT_EQ(avdtp::setConfiguration(2, 1, avdtp::kLocalSeid, ch->codec_info),
              (avdtp::Packet{0x20, 0x03, 0x04, 0x04, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x21, 0x15, 0x26, 0x26}));
    EXPECT_EQ(avdtp::framesPerPacket(672, ch->config.frameBytes()), 7);
}

TEST(Avdtp, Choose) {
    avdtp::SbcCaps s;
    s.rates = 0x10; s.modes = 0x02; s.blocks = 0x40; s.subbands = 0x04; s.allocation = 0x02;
    s.min_bitpool = 2; s.max_bitpool = 64;
    auto ch = avdtp::choose(s);
    ASSERT_TRUE(ch);
    EXPECT_EQ(ch->config.rate, 48000);
    EXPECT_EQ(ch->config.mode, sbc::Mode::Stereo);
    EXPECT_EQ(ch->config.blocks, 8);
    EXPECT_EQ(ch->config.allocation, sbc::Allocation::Snr);
    EXPECT_EQ(ch->config.bitpool, 51);
    EXPECT_EQ(ch->codec_info[0], 0x12);
    EXPECT_EQ(ch->codec_info[1], 0x40 | 0x04 | 0x02);
    s.modes = 0x08;                                  // mono only: a per-channel pool
    EXPECT_EQ(avdtp::choose(s)->config.bitpool, 29);
    s.subbands = 0x08;                               // 4 subbands only: not ours
    EXPECT_FALSE(avdtp::choose(s));
    s.subbands = 0x04; s.min_bitpool = 60; s.max_bitpool = 40;
    EXPECT_FALSE(avdtp::choose(s));
}

TEST(Avdtp, MediaPacket) {
    const uint8_t frames[] = {0x9C, 1, 2};
    const auto p = avdtp::mediaPacket(0x0102, 0x03040506, 0x46425831, 7, frames);
    EXPECT_EQ(p, (avdtp::Packet{0x80, 0x60, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x46, 0x42, 0x58, 0x31, 0x07, 0x9C, 1, 2}));
    EXPECT_EQ(avdtp::framesPerPacket(895, 119), 7);
    EXPECT_EQ(avdtp::framesPerPacket(4000, 119), 15);
    EXPECT_EQ(avdtp::framesPerPacket(13, 119), 0);
}
