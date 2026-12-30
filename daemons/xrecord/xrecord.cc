// xrecord — makes the video of the screen for the desktop, in a process and a sandbox of its
// own: what it costs or breaks isn't the desktop's. It ends with the recording.
//
//   xrecord WIDTH HEIGHT SLOT-BYTES RATE MIC START-US
//       0: the file   1: the desktop (record_wire.h)   3: the pictures   4: the microphone
//
// H.264 (OpenH264's) and Opus (libopus's) in an MP4 that can be played up to where it was
// written, should it be cut off. The colours, the scaling, the sound's rate and the file
// itself are by our own media layer (xkit/media): no ffmpeg in it.

#include "xserver/record_wire.h"
#include "xserver/sound_line.h"

#include "xkit/media/colour.h"
#include "xkit/media/mp4_write.h"
#include "xkit/media/resample.h"
#include "xkit/media/scale.h"

#include <opus.h>
#include <wels/codec_api.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/capsicum.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx::xserver::record;

namespace {

constexpr int kFile = 0, kDesktop = 1, kPictures = 3, kMic = 4;
constexpr int64_t kLate = 300'000;              // the sound is mixed this long after it was heard

int64_t now() {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000ll + t.tv_nsec / 1000;
}

void say(Kind kind, uint32_t slot = 0) {
    Message m{};
    m.kind = kind;
    m.slot = slot;
    (void)::send(kDesktop, &m, kHead, MSG_NOSIGNAL | MSG_EOR);
}
[[noreturn]] void failed() { say(Kind::Failed); ::_exit(1); }

// The pictures as H.264, each as good as the last (no bit rate is aimed at: a still page
// costs next to nothing, and text stays sharp as it scrolls).
class Encoder {
public:
    Encoder() = default;
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    ~Encoder() {
        if (!codec_) return;
        (void)codec_->Uninitialize();
        WelsDestroySVCEncoder(codec_);
    }

    bool open(uint32_t w, uint32_t h) {
        if (WelsCreateSVCEncoder(&codec_) != 0 || !codec_) { codec_ = nullptr; return false; }
        int quiet = WELS_LOG_QUIET;
        (void)codec_->SetOption(ENCODER_OPTION_TRACE_LEVEL, &quiet);
        SEncParamExt p;
        if (codec_->GetDefaultParams(&p) != 0) return false;
        constexpr int kQuality = 24, kMostBits = 50'000'000;       // (as sharp as x264's crf 21 was, and no larger)
        p.iUsageType = SCREEN_CONTENT_REAL_TIME;
        p.iPicWidth = static_cast<int>(w);
        p.iPicHeight = static_cast<int>(h);
        p.fMaxFrameRate = 30.0f;
        p.iRCMode = RC_OFF_MODE;
        p.iTargetBitrate = kMostBits;
        p.uiIntraPeriod = 90;
        p.bEnableFrameSkip = false;
        p.iEntropyCodingModeFlag = 1;
        p.iSpatialLayerNum = 1;
        const int slices = h >= 128 ? 2 : 1;
        p.iMultipleThreadIdc = static_cast<unsigned short>(slices);
        SSpatialLayerConfig& l = p.sSpatialLayers[0];
        l.iVideoWidth = p.iPicWidth;
        l.iVideoHeight = p.iPicHeight;
        l.fFrameRate = p.fMaxFrameRate;
        l.iSpatialBitrate = kMostBits;
        l.iDLayerQp = kQuality;
        l.uiProfileIdc = PRO_MAIN;
        l.sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
        l.sSliceArgument.uiSliceNum = static_cast<unsigned int>(slices);
        l.bVideoSignalTypePresent = l.bColorDescriptionPresent = true;
        l.bFullRange = false;
        l.uiVideoFormat = VF_UNDEF;
        l.uiColorPrimaries = CP_BT709;
        l.uiTransferCharacteristics = TRC_BT709;
        l.uiColorMatrix = CM_BT709;
        if (codec_->InitializeExt(&p) != 0) return false;

        // What a player needs before the first picture (in bytes(), till the first is added); the MP4's writer puts it its way.
        SFrameBSInfo head{};
        if (codec_->EncodeParameterSets(&head) != 0) return false;
        gather(head);
        return !bytes_.empty();
    }

    // One picture, at `pts` (90000 a second): its bytes, till the next.
    bool add(uint8_t* y, uint8_t* u, uint8_t* v, uint32_t w, uint32_t h, int64_t pts) {
        SSourcePicture in{};
        in.iColorFormat = videoFormatI420;
        in.iPicWidth = static_cast<int>(w);
        in.iPicHeight = static_cast<int>(h);
        in.pData[0] = y;
        in.pData[1] = u;
        in.pData[2] = v;
        in.iStride[0] = static_cast<int>(w);
        in.iStride[1] = in.iStride[2] = static_cast<int>(w / 2);
        in.uiTimeStamp = pts / 90;
        SFrameBSInfo out{};
        if (codec_->EncodeFrame(&in, &out) != cmResultSuccess) return false;
        key_ = out.eFrameType == videoFrameTypeIDR;
        bytes_.clear();
        if (out.eFrameType != videoFrameTypeSkip) gather(out);
        return true;
    }
    [[nodiscard]] const std::vector<uint8_t>& bytes() const noexcept { return bytes_; }
    [[nodiscard]] bool key() const noexcept { return key_; }

private:
    void gather(const SFrameBSInfo& info) {
        bytes_.clear();
        for (int i = 0; i < info.iLayerNum; ++i) {
            const SLayerBSInfo& l = info.sLayerInfo[i];
            size_t n = 0;
            for (int k = 0; k < l.iNalCount; ++k) n += static_cast<size_t>(l.pNalLengthInByte[k]);
            bytes_.insert(bytes_.end(), l.pBsBuf, l.pBsBuf + n);
        }
    }

    ISVCEncoder* codec_ = nullptr;
    std::vector<uint8_t> bytes_;
    bool key_ = false;
};

// The file, already open (descriptor 0): this process can open none.
class Out : public fbx::media::Sink {
public:
    bool append(std::span<const uint8_t> b) override { if (!put(at_, b)) return false; at_ += b.size(); return true; }
    bool overwrite(uint64_t at, std::span<const uint8_t> b) override { return at <= at_ && b.size() <= at_ - at && put(at, b); }
    bool sync() override { return ::fsync(kFile) == 0; }

private:
    static bool put(uint64_t at, std::span<const uint8_t> b) {
        for (size_t done = 0; done < b.size();) {
            const ssize_t n = ::pwrite(kFile, b.data() + done, b.size() - done, static_cast<off_t>(at + done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
    }
    uint64_t at_ = 0;
};

struct Video {
    // Opus runs at 48000 a second, whatever the desktop's sound does, 20 ms to a packet.
    static constexpr int kOpusRate = 48000, kOpusFrames = 960;

    Plan plan;
    Encoder encoder;
    Out out;
    fbx::media::Mp4Writer file{out};
    int picture_track = -1, sound_track = -1;
    std::vector<uint8_t> luma, blue, red;           // the picture, as the encoder takes it
    std::vector<uint8_t> scaled, lengths;
    fbx::media::FromBgra colours;
    std::unique_ptr<fbx::media::Scaler> scaler;
    uint32_t from_w = 0, from_h = 0;
    int64_t last_pts = -1;

    OpusEncoder* opus = nullptr;
    std::unique_ptr<fbx::media::Resampler> rate;    // (if the desktop's sound isn't at Opus's rate)
    std::vector<float> ready;                       // sound at Opus's rate, not yet in a packet
    int64_t packed = 0;                             // frames of it that are
    int ahead = 0;                                  // what a decoder gives before the first frame given

    explicit Video(const Plan& p) : plan(p) {}
    Video(const Video&) = delete;
    Video& operator=(const Video&) = delete;
    ~Video() { if (opus) opus_encoder_destroy(opus); }

    bool open() {
        if (!encoder.open(plan.w, plan.h)) return false;
        fbx::media::Track picture;
        picture.kind = fbx::media::Track::Video;
        picture.codec = "h264";
        picture.timescale = 90000;
        picture.width = static_cast<int>(plan.w);
        picture.height = static_cast<int>(plan.h);
        picture.extra = fbx::media::h264Setup(encoder.bytes());
        if (picture.extra.empty() || (picture_track = file.addTrack(picture)) < 0) return false;
        luma.assign(static_cast<size_t>(plan.w) * plan.h, 16);
        blue.assign(static_cast<size_t>(plan.w / 2) * (plan.h / 2), 128);
        red = blue;

        if (plan.rate) {
            int error = 0;
            opus = opus_encoder_create(kOpusRate, 2, OPUS_APPLICATION_AUDIO, &error);
            if (!opus || error != OPUS_OK) return false;
            if (opus_encoder_ctl(opus, OPUS_SET_BITRATE(160000)) != OPUS_OK || opus_encoder_ctl(opus, OPUS_GET_LOOKAHEAD(&ahead)) != OPUS_OK) return false;
            if (plan.rate != kOpusRate) {
                rate = std::make_unique<fbx::media::Resampler>(static_cast<int>(plan.rate), kOpusRate, 2);
                if (!rate->ok()) return false;
            }
            const uint8_t head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, static_cast<uint8_t>(ahead), static_cast<uint8_t>(ahead >> 8),
                                      0x80, 0xBB, 0, 0, 0, 0, 0};          // (version, channels, lead-in, 48000, no gain, left and right)
            fbx::media::Track sound;
            sound.kind = fbx::media::Track::Audio;
            sound.codec = "opus";
            sound.timescale = kOpusRate;
            sound.sample_rate = kOpusRate;
            sound.channels = 2;
            sound.bits = 16;
            sound.extra = fbx::media::opusSetup(head);
            if (sound.extra.empty() || (sound_track = file.addTrack(sound)) < 0) return false;
        }
        return true;
    }

    // Into the picture, its shape kept.
    bool take(const uint8_t* pixels, uint32_t w, uint32_t h) {
        const Place to = placeIn({plan.w, plan.h}, w, h);
        if (to.w != plan.w || to.h != plan.h) {         // black around it
            std::fill(luma.begin(), luma.end(), uint8_t{16});
            std::fill(blue.begin(), blue.end(), uint8_t{128});
            std::fill(red.begin(), red.end(), uint8_t{128});
        }
        // (An odd last row or column is left out; any other size is scaled to its place.)
        const bool same = to.w == (w & ~1u) && to.h == (h & ~1u);
        const uint8_t* from = pixels;
        ptrdiff_t stride = static_cast<ptrdiff_t>(w) * 4;
        if (!same) {
            if (!scaler || w != from_w || h != from_h) {
                scaler = std::make_unique<fbx::media::Scaler>(static_cast<int>(w), static_cast<int>(h), static_cast<int>(to.w), static_cast<int>(to.h), 4,
                                                              fbx::media::Scaler::Filter::Cubic);
                if (!scaler->ok()) { scaler.reset(); return false; }
                from_w = w;
                from_h = h;
            }
            stride = static_cast<ptrdiff_t>(to.w) * 4;
            scaled.resize(static_cast<size_t>(stride) * to.h);
            scaler->scale(pixels, static_cast<ptrdiff_t>(w) * 4, scaled.data(), stride);
            from = scaled.data();
        }
        fbx::media::PlanesOut planes;                   // (BT.709, the narrow range: what the encoder says of it)
        planes.y = luma.data() + static_cast<size_t>(to.y) * plan.w + to.x;
        planes.u = blue.data() + static_cast<size_t>(to.y / 2) * (plan.w / 2) + to.x / 2;
        planes.v = red.data() + static_cast<size_t>(to.y / 2) * (plan.w / 2) + to.x / 2;
        planes.y_stride = plan.w;
        planes.c_stride = plan.w / 2;
        return colours.convert(from, stride, static_cast<int>(to.w), static_cast<int>(to.h), planes);
    }
    bool show(int64_t us) {
        const int64_t pts = std::max<int64_t>((us - plan.start_us) * 9 / 100, last_pts + 1);
        last_pts = std::max<int64_t>(pts, 0);
        if (!encoder.add(luma.data(), blue.data(), red.data(), plan.w, plan.h, last_pts)) return false;
        if (encoder.bytes().empty()) return true;
        fbx::media::h264ToLengths(encoder.bytes(), lengths);
        if (lengths.empty()) return false;
        return file.add(picture_track, last_pts, last_pts, encoder.key(), lengths);
    }

    // What of `ready` fills whole packets, into the file; at the end, the rest too.
    bool pack(bool end) {
        // (At the end a decoder still owes `ahead` frames: silence pushes them out, and the last packet is as long as the sound was.)
        const int64_t all = packed + static_cast<int64_t>(ready.size() / 2);
        if (end) ready.resize(ready.size() + static_cast<size_t>(ahead) * 2, 0.0f);
        size_t at = 0;
        while (ready.size() - at >= static_cast<size_t>(kOpusFrames) * 2 || (end && at < ready.size())) {
            float last[kOpusFrames * 2] = {};
            const size_t have = std::min(ready.size() - at, static_cast<size_t>(kOpusFrames) * 2);
            std::copy_n(ready.begin() + static_cast<std::ptrdiff_t>(at), have, last);
            uint8_t coded[4000];
            const int n = opus_encode_float(opus, last, kOpusFrames, coded, static_cast<opus_int32>(sizeof(coded)));
            if (n < 0) return false;
            // What this packet decodes to began `ahead` frames before what was just given.
            const int64_t from = packed - ahead;
            const int64_t length = end ? std::clamp<int64_t>(all - from, 1, kOpusFrames) : kOpusFrames;
            if (!file.add(sound_track, from, from, true, std::span<const uint8_t>(coded, static_cast<size_t>(n)), length)) return false;
            packed += kOpusFrames;
            at += have;
            if (end && from + length >= all) { at = ready.size(); break; }
        }
        ready.erase(ready.begin(), ready.begin() + static_cast<std::ptrdiff_t>(at));
        return true;
    }
    bool hear(SoundLine& line, int64_t us) {
        std::vector<int16_t> pcm(static_cast<size_t>(plan.rate / 50) * 2);          // (20 ms)
        std::vector<float> as_float(pcm.size());
        while (line.take(us, pcm)) {
            for (size_t i = 0; i < pcm.size(); ++i) as_float[i] = static_cast<float>(pcm[i]) / 32768.0f;
            if (rate) rate->push(as_float, ready);
            else ready.insert(ready.end(), as_float.begin(), as_float.end());
            if (!pack(false)) return false;
        }
        return true;
    }
    bool finish() {
        if (opus) {
            if (rate) rate->finish(ready);
            if (!pack(true)) return false;
        }
        return file.finish();
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 7) return 2;
    const auto number = [&](int i) { return std::strtoll(argv[i], nullptr, 10); };
    const Plan plan{static_cast<uint32_t>(number(1)), static_cast<uint32_t>(number(2)), static_cast<uint32_t>(number(3)), static_cast<uint32_t>(number(4)), number(5) != 0, number(6)};
    if (videoSize(plan.w, plan.h) != Size{plan.w, plan.h} || plan.slot_bytes == 0) return 2;
    const size_t all = static_cast<size_t>(plan.slot_bytes) * kSlots;
    const auto* pixels = static_cast<const uint8_t*>(::mmap(nullptr, all, PROT_READ, MAP_SHARED, kPictures, 0));
    if (pixels == MAP_FAILED) return 1;
    ::close(kPictures);
    ::close(2);

    cap_rights_t r;
    cap_rights_init(&r, CAP_READ, CAP_WRITE, CAP_SEEK, CAP_FSTAT, CAP_FSYNC);
    if (::cap_rights_limit(kFile, &r) != 0) return 1;
    cap_rights_init(&r, CAP_RECV, CAP_SEND, CAP_EVENT);
    if (::cap_rights_limit(kDesktop, &r) != 0) return 1;
    if (plan.mic) {
        cap_rights_init(&r, CAP_READ, CAP_EVENT);
        if (::cap_rights_limit(kMic, &r) != 0) return 1;
    }
    const struct rlimit none{0, 0};
#if !__has_feature(address_sanitizer)        // (which takes terabytes of addresses for itself)
    const struct rlimit mem{3ull << 30, 3ull << 30};
    (void)::setrlimit(RLIMIT_AS, &mem);
#endif
    (void)::setrlimit(RLIMIT_CORE, &none);
    if (::cap_enter() != 0) return 1;

    Video video(plan);
    if (!video.open()) failed();
    SoundLine line(plan.rate ? plan.rate : 1, plan.start_us);
    int64_t last_shown = 0;
    bool any = false, mic = plan.mic;
    int64_t stop_at = 0;

    while (!stop_at) {
        pollfd fds[2] = {{kDesktop, POLLIN, 0}, {kMic, POLLIN, 0}};
        if (::poll(fds, mic ? 2 : 1, 50) < 0 && errno != EINTR) break;
        if (mic && fds[1].revents) {
            int16_t pcm[kSoundFrames * 2];
            const ssize_t n = ::read(kMic, pcm, sizeof(pcm));
            if (n > 0) line.add(1, now(), {pcm, static_cast<size_t>(n) / 4 * 2});
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) mic = false;    // unplugged
        }
        if (fds[0].revents) {
            Message m;
            const ssize_t n = ::recv(kDesktop, &m, sizeof(m), MSG_DONTWAIT);
            if (n == 0) stop_at = now();                // the desktop is gone: what there is, kept
            if (n >= static_cast<ssize_t>(kHead)) switch (m.kind) {
                case Kind::Picture: {
                    const bool fits = m.slot < kSlots && m.w >= 2 && m.h >= 2 && static_cast<uint64_t>(m.w) * m.h * 4 <= plan.slot_bytes;
                    const bool ok = fits && video.take(pixels + static_cast<size_t>(m.slot) * plan.slot_bytes, m.w, m.h);
                    say(Kind::Free, m.slot);
                    if (!ok || !video.show(m.us)) failed();
                    last_shown = m.us;
                    any = true;
                    break;
                }
                case Kind::Sound:
                    if (plan.rate && m.count <= kSoundFrames && n == static_cast<ssize_t>(sizeof(m))) line.add(0, m.us, {m.pcm, m.count * 2});
                    break;
                case Kind::Stop: stop_at = m.us; break;
                default: break;
            }
        }
        // A still screen is shown again now and then: players count on it.
        if (any && now() - last_shown > 1'000'000) {
            last_shown = now();
            if (!video.show(last_shown)) failed();
        }
        if (plan.rate && !video.hear(line, now() - kLate)) failed();
    }
    if (!any) failed();
    if (stop_at > last_shown && !video.show(stop_at)) failed();
    if (plan.rate && !video.hear(line, stop_at)) failed();
    if (!video.finish()) failed();
    say(Kind::Done);
    return 0;
}
