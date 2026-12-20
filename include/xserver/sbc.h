#pragma once

// SBC (low-complexity subband codec) encoder: the codec every Bluetooth A2DP sink
// must play. Written from the algorithm in the A2DP specification (appendix B):
// analysis filter bank, scale factors, bit allocation, quantization, frame
// packing with its CRC. FreeBSD-X's own; no other SBC code went into it.
//
// Eight subbands only (every sink takes them); 4, 8, 12 or 16 blocks; mono,
// dual channel, stereo or joint stereo; loudness or SNR allocation.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fbx::xserver::sbc {

enum class Mode : uint8_t { Mono = 0, DualChannel = 1, Stereo = 2, JointStereo = 3 };
enum class Allocation : uint8_t { Loudness = 0, Snr = 1 };

struct Config {
    int rate = 44100;                 // 16000, 32000, 44100 or 48000
    int blocks = 16;                  // 4, 8, 12 or 16
    Mode mode = Mode::JointStereo;
    Allocation allocation = Allocation::Loudness;
    int bitpool = 53;                 // 2..250 (stereo/joint); 2..16*subbands per channel

    [[nodiscard]] int channels() const { return mode == Mode::Mono ? 1 : 2; }
    static constexpr int kSubbands = 8;
    // Samples per channel in one frame.
    [[nodiscard]] int samplesPerFrame() const { return blocks * kSubbands; }
    // Bytes in one frame.
    [[nodiscard]] size_t frameBytes() const {
        const int ch = channels();
        size_t bits = (mode == Mode::Mono || mode == Mode::DualChannel)
            ? static_cast<size_t>(blocks) * ch * bitpool
            : static_cast<size_t>(blocks) * bitpool + (mode == Mode::JointStereo ? kSubbands : 0);
        return 4 + (4 * kSubbands * ch) / 8 + (bits + 7) / 8;
    }
    [[nodiscard]] bool valid() const {
        const bool rate_ok = rate == 16000 || rate == 32000 || rate == 44100 || rate == 48000;
        const bool blocks_ok = blocks == 4 || blocks == 8 || blocks == 12 || blocks == 16;
        const int max_pool = (mode == Mode::Mono || mode == Mode::DualChannel) ? 16 * kSubbands : 32 * kSubbands;
        return rate_ok && blocks_ok && bitpool >= 2 && bitpool <= std::min(max_pool, 250);
    }
};

namespace detail {

// The prototype low-pass filter's first half (it's symmetric about 40, p[0] = 0);
// the window is C[i + 16j] = (-1)^j p[i + 16j], the spec's table for 8 subbands.
inline constexpr double kProtoHalf[41] = {
     0.00000000E+00,  1.56575398E-04,  3.43256425E-04,  5.54620202E-04,
     8.23919506E-04,  1.13992507E-03,  1.47640169E-03,  1.78371725E-03,
     2.01182542E-03,  2.10371989E-03,  1.99454554E-03,  1.61656283E-03,
     9.02154502E-04, -1.78805361E-04, -1.64973098E-03, -3.49717454E-03,
    -5.65949473E-03, -8.02941163E-03, -1.04584443E-02, -1.27472335E-02,
    -1.46525263E-02, -1.59045603E-02, -1.62208471E-02, -1.53184106E-02,
    -1.29371806E-02, -8.85757540E-03, -2.92408442E-03,  4.91578024E-03,
     1.46404076E-02,  2.61098752E-02,  3.90751381E-02,  5.31873032E-02,
     6.79989431E-02,  8.29847578E-02,  9.75753918E-02,  1.11196689E-01,
     1.23264548E-01,  1.33264415E-01,  1.40753505E-01,  1.45389847E-01,
     1.46955068E-01,
};

struct Tables {
    std::array<double, 80> window{};
    std::array<std::array<double, 16>, 8> matrix{};
    Tables() {
        for (int i = 0; i < 80; ++i) {
            const double p = kProtoHalf[i <= 40 ? i : 80 - i];
            window[i] = ((i / 16) % 2) ? -p : p;
        }
        for (int i = 0; i < 8; ++i)
            for (int k = 0; k < 16; ++k)
                matrix[i][k] = std::cos((i + 0.5) * (k - 4) * M_PI / 8.0);
    }
};
inline const Tables& tables() { static const Tables t; return t; }

// Loudness offsets for 8 subbands, by rate (16, 32, 44.1, 48 kHz).
inline constexpr int kOffset8[4][8] = {
    {-2, 0, 0, 0, 0, 0, 0, 1},
    {-3, 0, 0, 0, 0, 0, 1, 2},
    {-4, 0, 0, 0, 0, 0, 1, 2},
    {-4, 0, 0, 0, 0, 0, 1, 2},
};

inline int rateIndex(int rate) { return rate == 16000 ? 0 : rate == 32000 ? 1 : rate == 44100 ? 2 : 3; }

// CRC-8, x^8 + x^4 + x^3 + x^2 + 1, start 0x0F, over `nbits` bits MSB first.
inline uint8_t crc8(std::span<const uint8_t> data, size_t nbits) {
    uint8_t crc = 0x0F;
    for (size_t i = 0; i < nbits; ++i) {
        const bool bit = (data[i / 8] >> (7 - i % 8)) & 1;
        const bool top = crc & 0x80;
        crc = static_cast<uint8_t>(crc << 1);
        if (top != bit) crc ^= 0x1D;
    }
    return crc;
}

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}
    void put(uint32_t v, int bits) {
        for (int b = bits - 1; b >= 0; --b) {
            if (pos_ % 8 == 0) out_.push_back(0);
            if ((v >> b) & 1) out_.back() |= static_cast<uint8_t>(0x80 >> (pos_ % 8));
            ++pos_;
        }
    }
    [[nodiscard]] size_t pos() const { return pos_; }
private:
    std::vector<uint8_t>& out_;
    size_t pos_ = 0;
};

// Bits per subband for one channel (channels = 1) or both together (stereo/joint),
// per the spec's allocation.
inline void allocate(const Config& c, const int sf[2][8], int nch, int chan0, int bits[2][8]) {
    int need[2][8] = {};
    int max_need = 0;
    const int ri = rateIndex(c.rate);
    for (int ch = chan0; ch < chan0 + nch; ++ch)
        for (int sb = 0; sb < 8; ++sb) {
            int n;
            if (c.allocation == Allocation::Snr) n = sf[ch][sb];
            else if (sf[ch][sb] == 0) n = -5;
            else {
                const int loud = sf[ch][sb] - kOffset8[ri][sb];
                n = loud > 0 ? loud / 2 : loud;
            }
            need[ch][sb] = n;
            max_need = std::max(max_need, n);
        }
    int bitcount = 0, slicecount = 0, bitslice = max_need + 1;
    do {
        --bitslice;
        bitcount += slicecount;
        slicecount = 0;
        for (int ch = chan0; ch < chan0 + nch; ++ch)
            for (int sb = 0; sb < 8; ++sb) {
                if (need[ch][sb] > bitslice + 1 && need[ch][sb] < bitslice + 16) ++slicecount;
                else if (need[ch][sb] == bitslice + 1) slicecount += 2;
            }
    } while (bitcount + slicecount < c.bitpool);
    if (bitcount + slicecount == c.bitpool) { bitcount += slicecount; --bitslice; }
    for (int ch = chan0; ch < chan0 + nch; ++ch)
        for (int sb = 0; sb < 8; ++sb)
            bits[ch][sb] = need[ch][sb] < bitslice + 2 ? 0 : std::min(need[ch][sb] - bitslice, 16);
    // The leftover bits, a subband at a time (alternating channels when both share).
    auto walk = [&](auto&& step) {
        int ch = chan0, sb = 0;
        while (bitcount < c.bitpool && sb < 8) {
            step(ch, sb);
            if (nch == 2 && ch == chan0) ch = chan0 + 1;
            else { ch = chan0; ++sb; }
        }
    };
    walk([&](int ch, int sb) {
        if (bits[ch][sb] >= 2 && bits[ch][sb] < 16) { ++bits[ch][sb]; ++bitcount; }
        else if (need[ch][sb] == bitslice + 1 && c.bitpool > bitcount + 1) { bits[ch][sb] = 2; bitcount += 2; }
    });
    walk([&](int ch, int sb) {
        if (bits[ch][sb] < 16) { ++bits[ch][sb]; ++bitcount; }
    });
}

}  // namespace detail

class Encoder {
public:
    explicit Encoder(Config c) : c_(c) {}

    [[nodiscard]] const Config& config() const { return c_; }

    // Encode one frame from interleaved 16-bit samples: samplesPerFrame() per
    // channel (so ×2 values for two channels). Appends the frame to `out`.
    void encodeFrame(std::span<const int16_t> pcm, std::vector<uint8_t>& out) {
        const int nch = c_.channels();
        const int blocks = c_.blocks;
        // Analysis: subband samples [block][channel][subband].
        double s[16][2][8];
        const auto& t = detail::tables();
        for (int blk = 0; blk < blocks; ++blk)
            for (int ch = 0; ch < nch; ++ch) {
                auto& x = x_[ch];
                std::copy_backward(x.begin(), x.end() - 8, x.end());     // X[i] = X[i-8]
                for (int i = 7; i >= 0; --i) x[i] = pcm[static_cast<size_t>((blk * 8 + (7 - i)) * nch + ch)];
                double y[16] = {};
                for (int i = 0; i < 16; ++i)
                    for (int j = 0; j < 5; ++j) y[i] += t.window[i + j * 16] * x[i + j * 16];
                for (int sb = 0; sb < 8; ++sb) {
                    double v = 0;
                    for (int k = 0; k < 16; ++k) v += t.matrix[sb][k] * y[k];
                    s[blk][ch][sb] = v;
                }
            }

        auto scaleFactor = [&](int ch, int sb, bool ms, int which) {
            double peak = 0;
            for (int blk = 0; blk < blocks; ++blk) {
                double v = s[blk][ch][sb];
                if (ms) v = which == 0 ? (s[blk][0][sb] + s[blk][1][sb]) / 2 : (s[blk][0][sb] - s[blk][1][sb]) / 2;
                peak = std::max(peak, std::fabs(v));
            }
            int f = 0;
            while (f < 15 && peak >= std::ldexp(1.0, f + 1)) ++f;
            return f;
        };

        int sf[2][8] = {};
        int join = 0;          // bit (7 - sb): that subband is mid/side
        for (int ch = 0; ch < nch; ++ch)
            for (int sb = 0; sb < 8; ++sb) sf[ch][sb] = scaleFactor(ch, sb, false, 0);
        if (c_.mode == Mode::JointStereo) {
            for (int sb = 0; sb < 7; ++sb) {        // (the last subband is never joined)
                const int m = scaleFactor(0, sb, true, 0), d = scaleFactor(0, sb, true, 1);
                if (m + d < sf[0][sb] + sf[1][sb]) {
                    join |= 1 << (7 - sb);
                    sf[0][sb] = m;
                    sf[1][sb] = d;
                    for (int blk = 0; blk < blocks; ++blk) {
                        const double l = s[blk][0][sb], r = s[blk][1][sb];
                        s[blk][0][sb] = (l + r) / 2;
                        s[blk][1][sb] = (l - r) / 2;
                    }
                }
            }
        }

        int bits[2][8] = {};
        if (c_.mode == Mode::Stereo || c_.mode == Mode::JointStereo) detail::allocate(c_, sf, 2, 0, bits);
        else for (int ch = 0; ch < nch; ++ch) detail::allocate(c_, sf, 1, ch, bits);

        // Pack.
        const size_t start = out.size();
        std::vector<uint8_t> frame;
        detail::BitWriter w(frame);
        w.put(0x9C, 8);
        const int ri = detail::rateIndex(c_.rate);
        w.put(static_cast<uint32_t>(ri), 2);
        w.put(static_cast<uint32_t>(blocks / 4 - 1), 2);
        w.put(static_cast<uint32_t>(c_.mode), 2);
        w.put(static_cast<uint32_t>(c_.allocation), 1);
        w.put(1, 1);                                  // 8 subbands
        w.put(static_cast<uint32_t>(c_.bitpool), 8);
        w.put(0, 8);                                  // CRC, filled in below
        if (c_.mode == Mode::JointStereo) w.put(static_cast<uint32_t>(join), 8);
        for (int ch = 0; ch < nch; ++ch)
            for (int sb = 0; sb < 8; ++sb) w.put(static_cast<uint32_t>(sf[ch][sb]), 4);
        // CRC over header bytes 1-2, then the join bits and scale factors.
        {
            std::vector<uint8_t> crc_in{frame[1], frame[2]};
            for (size_t i = 4; i < frame.size(); ++i) crc_in.push_back(frame[i]);
            const size_t nbits = 16 + (w.pos() - 32);
            frame[3] = detail::crc8(crc_in, nbits);
        }
        for (int blk = 0; blk < blocks; ++blk)
            for (int ch = 0; ch < nch; ++ch)
                for (int sb = 0; sb < 8; ++sb) {
                    const int b = bits[ch][sb];
                    if (b == 0) continue;
                    const double levels = std::ldexp(1.0, b) - 1;
                    const double scale = std::ldexp(1.0, sf[ch][sb] + 1);
                    double q = std::floor((s[blk][ch][sb] / scale + 1.0) * levels / 2.0);
                    q = std::clamp(q, 0.0, levels);
                    w.put(static_cast<uint32_t>(q), b);
                }
        out.insert(out.end(), frame.begin(), frame.end());
        (void)start;
    }

private:
    Config c_;
    std::array<std::array<double, 80>, 2> x_{};
};

}  // namespace fbx::xserver::sbc
