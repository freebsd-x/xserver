// xrecord — makes the video of the screen for the desktop, in a process and a sandbox of its
// own: what it costs or breaks isn't the desktop's. It ends with the recording.
//
//   xrecord WIDTH HEIGHT SLOT-BYTES RATE MIC START-US
//       0: the file   1: the desktop (record_wire.h)   3: the pictures   4: the microphone
//
// H.264 (OpenH264's) and AAC in an MP4 that can be played up to where it was written, should it be cut off.

#include "xserver/record_wire.h"
#include "xserver/sound_line.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}
#include <wels/codec_api.h>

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

    bool open(uint32_t w, uint32_t h, AVCodecParameters* par) {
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

        // What a player needs before the first picture; the MP4's writer puts it its way.
        SFrameBSInfo head{};
        if (codec_->EncodeParameterSets(&head) != 0) return false;
        gather(head);
        if (bytes_.empty()) return false;
        par->extradata = static_cast<uint8_t*>(av_mallocz(bytes_.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata) return false;
        std::memcpy(par->extradata, bytes_.data(), bytes_.size());
        par->extradata_size = static_cast<int>(bytes_.size());
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = AV_CODEC_ID_H264;
        par->format = AV_PIX_FMT_YUV420P;
        par->width = p.iPicWidth;
        par->height = p.iPicHeight;
        par->profile = AV_PROFILE_H264_MAIN;
        par->color_space = AVCOL_SPC_BT709;
        par->color_primaries = AVCOL_PRI_BT709;
        par->color_trc = AVCOL_TRC_BT709;
        par->color_range = AVCOL_RANGE_MPEG;
        return true;
    }

    // One picture, at `pts` (90000 a second): its bytes, till the next.
    bool add(const AVFrame& f, int64_t pts) {
        SSourcePicture in{};
        in.iColorFormat = videoFormatI420;
        in.iPicWidth = f.width;
        in.iPicHeight = f.height;
        for (int i = 0; i < 3; ++i) {
            in.pData[i] = f.data[i];
            in.iStride[i] = f.linesize[i];
        }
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

struct Video {
    Plan plan;
    Encoder encoder;
    AVFormatContext* file = nullptr;
    AVCodecContext* sound = nullptr;
    AVStream *picture_stream = nullptr, *sound_stream = nullptr;
    AVFrame *picture = nullptr, *piece = nullptr;
    AVPacket* packet = av_packet_alloc();
    SwsContext* scaler = nullptr;
    uint32_t from_w = 0, from_h = 0;
    int64_t last_pts = -1;

    explicit Video(const Plan& p) : plan(p) {}

    static int write(void*, const uint8_t* at, int n) {
        for (int left = n; left > 0;) {
            const ssize_t w = ::write(kFile, at, static_cast<size_t>(left));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return AVERROR(errno ? errno : EIO);
            at += w;
            left -= static_cast<int>(w);
        }
        return n;
    }
    static int64_t seek(void*, int64_t to, int whence) {
        if (whence == AVSEEK_SIZE) { struct stat st{}; return ::fstat(kFile, &st) == 0 ? st.st_size : -1; }
        return ::lseek(kFile, to, whence & ~AVSEEK_FORCE);
    }

    bool open() {
        if (avformat_alloc_output_context2(&file, nullptr, "mp4", nullptr) < 0) return false;
        constexpr int kBuffer = 1 << 16;
        file->pb = avio_alloc_context(static_cast<uint8_t*>(av_malloc(kBuffer)), kBuffer, 1, nullptr, nullptr, &write, &seek);
        if (!file->pb) return false;

        picture_stream = avformat_new_stream(file, nullptr);
        if (!picture_stream || !encoder.open(plan.w, plan.h, picture_stream->codecpar)) return false;
        picture_stream->time_base = {1, 90000};
        picture = av_frame_alloc();
        if (!picture) return false;
        picture->format = AV_PIX_FMT_YUV420P;
        picture->width = static_cast<int>(plan.w);
        picture->height = static_cast<int>(plan.h);
        if (av_frame_get_buffer(picture, 0) < 0) return false;

        if (plan.rate) {
            const AVCodec* aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
            if (!aac || !(sound = avcodec_alloc_context3(aac))) return false;
            sound->sample_fmt = AV_SAMPLE_FMT_FLTP;
            sound->sample_rate = static_cast<int>(plan.rate);
            av_channel_layout_default(&sound->ch_layout, 2);
            sound->bit_rate = 160000;
            sound->time_base = {1, sound->sample_rate};
            sound->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            if (avcodec_open2(sound, aac, nullptr) < 0) return false;
            sound_stream = avformat_new_stream(file, nullptr);
            if (!sound_stream || avcodec_parameters_from_context(sound_stream->codecpar, sound) < 0) return false;
            sound_stream->time_base = sound->time_base;
            piece = av_frame_alloc();
            piece->format = sound->sample_fmt;
            piece->nb_samples = sound->frame_size;
            piece->sample_rate = sound->sample_rate;
            (void)av_channel_layout_copy(&piece->ch_layout, &sound->ch_layout);
            if (av_frame_get_buffer(piece, 0) < 0) return false;
        }
        AVDictionary* how = nullptr;
        av_dict_set(&how, "movflags", "+hybrid_fragmented+frag_keyframe", 0);
        const int e = avformat_write_header(file, &how);
        av_dict_free(&how);
        return e >= 0;
    }

    bool send(AVCodecContext* codec, AVStream* stream, const AVFrame* frame) {
        if (avcodec_send_frame(codec, frame) < 0) return false;
        for (;;) {
            const int e = avcodec_receive_packet(codec, packet);
            if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
            if (e < 0) return false;
            av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            if (av_interleaved_write_frame(file, packet) < 0) return false;
        }
    }

    // Into `picture`, its shape kept.
    bool take(const uint8_t* pixels, uint32_t w, uint32_t h) {
        if (av_frame_make_writable(picture) < 0) return false;
        const Place to = placeIn({plan.w, plan.h}, w, h);
        if (to.w != plan.w || to.h != plan.h)           // black around it
            for (int p = 0; p < 3; ++p)
                std::memset(picture->data[p], p ? 128 : 16, static_cast<size_t>(picture->linesize[p]) * (p ? plan.h / 2 : plan.h));
        if (!scaler || w != from_w || h != from_h) {
            sws_freeContext(scaler);
            const bool same = to.w == (w & ~1u) && to.h == (h & ~1u);
            scaler = sws_getContext(static_cast<int>(same ? to.w : w), static_cast<int>(same ? to.h : h), AV_PIX_FMT_BGR0, static_cast<int>(to.w), static_cast<int>(to.h),
                                    AV_PIX_FMT_YUV420P, same ? SWS_FAST_BILINEAR : SWS_BICUBIC, nullptr, nullptr, nullptr);
            if (!scaler) return false;
            const int* k = sws_getCoefficients(SWS_CS_ITU709);
            (void)sws_setColorspaceDetails(scaler, k, 1, k, 0, 0, 1 << 16, 1 << 16);
            from_w = w;
            from_h = h;
        }
        const uint8_t* in[4] = {pixels, nullptr, nullptr, nullptr};
        const int stride[4] = {static_cast<int>(w * 4), 0, 0, 0};
        uint8_t* out[4] = {picture->data[0] + static_cast<size_t>(to.y) * static_cast<size_t>(picture->linesize[0]) + to.x,
                           picture->data[1] + static_cast<size_t>(to.y / 2) * static_cast<size_t>(picture->linesize[1]) + to.x / 2,
                           picture->data[2] + static_cast<size_t>(to.y / 2) * static_cast<size_t>(picture->linesize[2]) + to.x / 2, nullptr};
        const bool same = to.h == (h & ~1u) && to.w == (w & ~1u);
        return sws_scale(scaler, in, stride, 0, static_cast<int>(same ? to.h : h), out, picture->linesize) > 0;
    }
    bool show(int64_t us) {
        const int64_t pts = std::max<int64_t>((us - plan.start_us) * 9 / 100, last_pts + 1);
        last_pts = std::max<int64_t>(pts, 0);
        if (!encoder.add(*picture, last_pts)) return false;
        const auto& bytes = encoder.bytes();
        if (bytes.empty()) return true;
        if (av_new_packet(packet, static_cast<int>(bytes.size())) < 0) return false;
        std::memcpy(packet->data, bytes.data(), bytes.size());
        packet->pts = packet->dts = last_pts;
        if (encoder.key()) packet->flags |= AV_PKT_FLAG_KEY;
        av_packet_rescale_ts(packet, {1, 90000}, picture_stream->time_base);
        packet->stream_index = picture_stream->index;
        return av_interleaved_write_frame(file, packet) >= 0;
    }
    bool hear(SoundLine& line, int64_t us) {
        std::vector<int16_t> pcm(static_cast<size_t>(piece->nb_samples) * 2);
        while (true) {
            const int64_t at = line.taken();
            if (!line.take(us, pcm)) return true;
            if (av_frame_make_writable(piece) < 0) return false;
            for (int c = 0; c < 2; ++c) {
                auto* out = reinterpret_cast<float*>(piece->data[c]);
                for (int i = 0; i < piece->nb_samples; ++i) out[i] = static_cast<float>(pcm[static_cast<size_t>(i * 2 + c)]) / 32768.0f;
            }
            piece->pts = at;
            if (!send(sound, sound_stream, piece)) return false;
        }
    }
    bool finish() {
        if (sound && !send(sound, sound_stream, nullptr)) return false;
        if (av_write_trailer(file) < 0) return false;
        avio_flush(file->pb);
        return file->pb->error == 0 && ::fsync(kFile) == 0;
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
    const struct rlimit mem{3ull << 30, 3ull << 30}, none{0, 0};
    (void)::setrlimit(RLIMIT_AS, &mem);
    (void)::setrlimit(RLIMIT_CORE, &none);
    if (::cap_enter() != 0) return 1;
    av_log_set_level(AV_LOG_QUIET);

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
