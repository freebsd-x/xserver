#pragma once

// AVDTP (audio/video distribution transport protocol) as an A2DP source: the
// signalling that finds a sink's SBC endpoint, configures it, opens and starts
// the stream, and the media packets (RTP + SBC) after. Pure packet building and
// parsing; the sockets are the caller's. From the AVDTP 1.3 and A2DP 1.3
// specifications.

#include "xserver/sbc.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace fbx::xserver::avdtp {

inline constexpr uint16_t kPsm = 0x0019;    // signalling and media channels alike

enum class Signal : uint8_t {
    Discover = 0x01, GetCapabilities = 0x02, SetConfiguration = 0x03, GetConfiguration = 0x04,
    Reconfigure = 0x05, Open = 0x06, Start = 0x07, Close = 0x08, Suspend = 0x09, Abort = 0x0A,
    SecurityControl = 0x0B, GetAllCapabilities = 0x0C, DelayReport = 0x0D,
};

enum class MessageType : uint8_t { Command = 0, GeneralReject = 1, Accept = 2, Reject = 3 };

namespace category {
inline constexpr uint8_t MediaTransport = 0x01;
inline constexpr uint8_t MediaCodec     = 0x07;
inline constexpr uint8_t DelayReporting = 0x08;
}  // namespace category

using Packet = std::vector<uint8_t>;

// A single-packet message (every one we send fits: they're a few bytes).
inline Packet message(uint8_t label, MessageType type, Signal sig, std::span<const uint8_t> params = {}) {
    Packet p{static_cast<uint8_t>(((label & 0x0F) << 4) | static_cast<uint8_t>(type)),
             static_cast<uint8_t>(static_cast<uint8_t>(sig) & 0x3F)};
    p.insert(p.end(), params.begin(), params.end());
    return p;
}
inline Packet command(uint8_t label, Signal sig, std::span<const uint8_t> params = {}) {
    return message(label, MessageType::Command, sig, params);
}
inline Packet seidCommand(uint8_t label, Signal sig, uint8_t seid) {
    const uint8_t p[] = {static_cast<uint8_t>(seid << 2)};
    return command(label, sig, p);
}

struct Header {
    uint8_t label;
    MessageType type;
    Signal signal;
    std::span<const uint8_t> params;
};
// Single packets only (fragmented ones are for messages far longer than ours).
inline std::optional<Header> parse(std::span<const uint8_t> p) {
    if (p.size() < 2 || ((p[0] >> 2) & 0x03) != 0) return std::nullopt;
    return Header{static_cast<uint8_t>(p[0] >> 4), static_cast<MessageType>(p[0] & 0x03),
                  static_cast<Signal>(p[1] & 0x3F), p.subspan(2)};
}

// ── Discover ────────────────────────────────────────────────────────────────
struct Endpoint {
    uint8_t seid;
    bool in_use;
    uint8_t media_type;     // 0 audio
    bool sink;
};
inline std::vector<Endpoint> parseDiscover(std::span<const uint8_t> params) {
    std::vector<Endpoint> out;
    for (size_t i = 0; i + 1 < params.size(); i += 2)
        out.push_back({static_cast<uint8_t>(params[i] >> 2), (params[i] & 0x02) != 0,
                       static_cast<uint8_t>(params[i + 1] >> 4), (params[i + 1] & 0x08) != 0});
    return out;
}

// ── Capabilities ─────────────────────────────────────────────────────────────
// What an SBC endpoint takes: one bit per choice, as in the codec information.
struct SbcCaps {
    uint8_t rates = 0;        // 0x80 16k, 0x40 32k, 0x20 44.1k, 0x10 48k
    uint8_t modes = 0;        // 0x08 mono, 0x04 dual, 0x02 stereo, 0x01 joint
    uint8_t blocks = 0;       // 0x80 4, 0x40 8, 0x20 12, 0x10 16
    uint8_t subbands = 0;     // 0x08 4, 0x04 8
    uint8_t allocation = 0;   // 0x02 SNR, 0x01 loudness
    uint8_t min_bitpool = 2, max_bitpool = 53;
};
struct Capabilities {
    std::optional<SbcCaps> sbc;
    bool delay_reporting = false;
};
inline Capabilities parseCapabilities(std::span<const uint8_t> params) {
    Capabilities c;
    size_t i = 0;
    while (i + 2 <= params.size()) {
        const uint8_t cat = params[i], len = params[i + 1];
        if (i + 2 + len > params.size()) break;
        const auto v = params.subspan(i + 2, len);
        if (cat == category::MediaCodec && len >= 6 && (v[0] >> 4) == 0 && v[1] == 0x00) {   // audio, SBC
            SbcCaps s;
            s.rates = v[2] & 0xF0;
            s.modes = v[2] & 0x0F;
            s.blocks = v[3] & 0xF0;
            s.subbands = v[3] & 0x0C;
            s.allocation = v[3] & 0x03;
            s.min_bitpool = v[4];
            s.max_bitpool = v[5];
            c.sbc = s;
        } else if (cat == category::DelayReporting) {
            c.delay_reporting = true;
        }
        i += 2 + len;
    }
    return c;
}

// The best setting both take: 44.1 kHz (else 48, 32, 16), joint stereo (else stereo,
// dual, mono), 16 blocks, 8 subbands, loudness; the bitpool the A2DP spec
// recommends for high quality (53 at 44.1, 51 at 48), within the sink's range.
// nullopt if there's nothing in common (no 8 subbands, say).
struct Choice {
    sbc::Config config;
    std::array<uint8_t, 4> codec_info;
};
inline std::optional<Choice> choose(const SbcCaps& s) {
    if (!(s.subbands & 0x04) || s.min_bitpool > s.max_bitpool || s.max_bitpool < 2) return std::nullopt;
    Choice ch{};
    uint8_t rate_bit, mode_bit, blocks_bit, alloc_bit;
    if (s.rates & 0x20) { rate_bit = 0x20; ch.config.rate = 44100; }
    else if (s.rates & 0x10) { rate_bit = 0x10; ch.config.rate = 48000; }
    else if (s.rates & 0x40) { rate_bit = 0x40; ch.config.rate = 32000; }
    else if (s.rates & 0x80) { rate_bit = 0x80; ch.config.rate = 16000; }
    else return std::nullopt;
    if (s.modes & 0x01) { mode_bit = 0x01; ch.config.mode = sbc::Mode::JointStereo; }
    else if (s.modes & 0x02) { mode_bit = 0x02; ch.config.mode = sbc::Mode::Stereo; }
    else if (s.modes & 0x04) { mode_bit = 0x04; ch.config.mode = sbc::Mode::DualChannel; }
    else if (s.modes & 0x08) { mode_bit = 0x08; ch.config.mode = sbc::Mode::Mono; }
    else return std::nullopt;
    if (s.blocks & 0x10) { blocks_bit = 0x10; ch.config.blocks = 16; }
    else if (s.blocks & 0x20) { blocks_bit = 0x20; ch.config.blocks = 12; }
    else if (s.blocks & 0x40) { blocks_bit = 0x40; ch.config.blocks = 8; }
    else if (s.blocks & 0x80) { blocks_bit = 0x80; ch.config.blocks = 4; }
    else return std::nullopt;
    if (s.allocation & 0x01) { alloc_bit = 0x01; ch.config.allocation = sbc::Allocation::Loudness; }
    else if (s.allocation & 0x02) { alloc_bit = 0x02; ch.config.allocation = sbc::Allocation::Snr; }
    else return std::nullopt;
    const bool two_shared = ch.config.mode == sbc::Mode::Stereo || ch.config.mode == sbc::Mode::JointStereo;
    int pool = ch.config.rate == 48000 ? 51 : 53;
    if (!two_shared) pool = ch.config.rate == 48000 ? 29 : 31;    // per channel (mono / dual)
    pool = std::clamp<int>(pool, s.min_bitpool, s.max_bitpool);
    ch.config.bitpool = pool;
    if (!ch.config.valid()) return std::nullopt;
    ch.codec_info = {static_cast<uint8_t>(rate_bit | mode_bit), static_cast<uint8_t>(blocks_bit | 0x04 | alloc_bit),
                     static_cast<uint8_t>(pool), static_cast<uint8_t>(pool)};
    return ch;
}

inline Packet setConfiguration(uint8_t label, uint8_t acp_seid, uint8_t int_seid, const std::array<uint8_t, 4>& info) {
    const uint8_t p[] = {static_cast<uint8_t>(acp_seid << 2), static_cast<uint8_t>(int_seid << 2),
                         category::MediaTransport, 0,
                         category::MediaCodec, 6, 0x00 /* audio */, 0x00 /* SBC */,
                         info[0], info[1], info[2], info[3]};
    return command(label, Signal::SetConfiguration, p);
}

// Our own endpoint, for a sink that asks us (some do, on connecting): an SBC source.
inline constexpr uint8_t kLocalSeid = 1;
inline Packet discoverAnswer(uint8_t label) {
    const uint8_t p[] = {static_cast<uint8_t>(kLocalSeid << 2), 0x00 /* audio, source */};
    return message(label, MessageType::Accept, Signal::Discover, p);
}
inline Packet capabilitiesAnswer(uint8_t label, Signal sig) {
    const uint8_t p[] = {category::MediaTransport, 0,
                         category::MediaCodec, 6, 0x00, 0x00,
                         0x20 | 0x10 | 0x0F, 0x10 | 0x20 | 0x40 | 0x80 | 0x04 | 0x03, 2, 53};
    return message(label, MessageType::Accept, sig, p);
}

// ── Media packets ───────────────────────────────────────────────────────────
// RTP (version 2, payload type 96) + the SBC payload header (frame count) + frames.
inline Packet mediaPacket(uint16_t seq, uint32_t timestamp, uint32_t ssrc, uint8_t frames,
                          std::span<const uint8_t> sbc_frames) {
    Packet p{0x80, 0x60,
             static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq),
             static_cast<uint8_t>(timestamp >> 24), static_cast<uint8_t>(timestamp >> 16),
             static_cast<uint8_t>(timestamp >> 8), static_cast<uint8_t>(timestamp),
             static_cast<uint8_t>(ssrc >> 24), static_cast<uint8_t>(ssrc >> 16),
             static_cast<uint8_t>(ssrc >> 8), static_cast<uint8_t>(ssrc),
             static_cast<uint8_t>(frames & 0x0F)};
    p.insert(p.end(), sbc_frames.begin(), sbc_frames.end());
    return p;
}
inline constexpr size_t kMediaHeaderBytes = 13;

// How many frames fit a media packet for an outgoing MTU (at most 15).
inline int framesPerPacket(size_t mtu, size_t frame_bytes) {
    if (mtu <= kMediaHeaderBytes || frame_bytes == 0) return 0;
    return static_cast<int>(std::min<size_t>(15, (mtu - kMediaHeaderBytes) / frame_bytes));
}

}  // namespace fbx::xserver::avdtp
