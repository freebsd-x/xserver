#include "xserver/a2dp_source.h"

#include <iostream>
#include <system_error>
#include <sys/socket.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace fbx::xserver {

namespace {
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void closeFd(int& fd) { if (fd >= 0) ::close(fd); fd = -1; }
void nonBlocking(int fd) { ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK); }
constexpr int64_t kAnswerMs = 3000;
}  // namespace

bool A2dpSource::start(uint32_t pcm_rate) {
    stop();
    int sv[2], wk[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return false;
    if (::pipe2(wk, O_CLOEXEC) != 0) { ::close(sv[0]); ::close(sv[1]); return false; }
    const int one = 1;
    (void)::setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    const int buf = 64 * 1024;       // ~370 ms at 44.1 kHz: room while the stream starts
    (void)::setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    nonBlocking(sv[0]);
    nonBlocking(sv[1]);
    pcm_read_ = sv[0];
    pcm_write_ = sv[1];
    wake_read_ = wk[0];
    wake_write_ = wk[1];
    pcm_rate_ = pcm_rate;
    stopping_ = false;
    label_ = 0;
    state_ = State::Starting;
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error& e) {
        std::cerr << "[A2DP] It couldn't be started: " << e.what() << "\n";
        stop();
        state_ = State::Ended;
        return false;
    }
    return true;
}

void A2dpSource::stop() {
    if (thread_.joinable()) {
        stopping_ = true;
        if (wake_write_ >= 0) (void)::write(wake_write_, "x", 1);
        thread_.join();
    }
    closeFd(pcm_read_);
    closeFd(pcm_write_);
    closeFd(wake_read_);
    closeFd(wake_write_);
}

void A2dpSource::set(State s, const std::string& why) {
    state_ = s;
    if (hooks_.changed) hooks_.changed(s, why);
}

void A2dpSource::run() {
    if (setUp()) stream();
    if (sig_ >= 0 && remote_seid_) {
        // Polite close: the sink may hold the endpoint otherwise.
        const auto c = avdtp::seidCommand(label_++, avdtp::Signal::Close, remote_seid_);
        (void)::send(sig_, c.data(), c.size(), MSG_NOSIGNAL);
    }
    closeFd(media_);
    closeFd(sig_);
    remote_seid_ = 0;
    if (state_ != State::Ended) set(State::Ended, stopping_ ? "stopped" : "the stream ended");
}

bool A2dpSource::answer(const avdtp::Header& h) {
    avdtp::Packet r;
    bool go_on = true;
    switch (h.signal) {
    case avdtp::Signal::Discover:
        r = avdtp::discoverAnswer(h.label);
        break;
    case avdtp::Signal::GetCapabilities:
    case avdtp::Signal::GetAllCapabilities:
        r = avdtp::capabilitiesAnswer(h.label, h.signal);
        break;
    case avdtp::Signal::DelayReport:
        r = avdtp::message(h.label, avdtp::MessageType::Accept, h.signal);
        break;
    case avdtp::Signal::Suspend:
        r = avdtp::message(h.label, avdtp::MessageType::Accept, h.signal);
        if (state_ == State::Streaming) set(State::Paused, "the sink suspended it");
        break;
    case avdtp::Signal::Start:
        r = avdtp::message(h.label, avdtp::MessageType::Accept, h.signal);
        if (state_ == State::Paused) set(State::Streaming, "the sink resumed it");
        break;
    case avdtp::Signal::Close:
    case avdtp::Signal::Abort:
        r = avdtp::message(h.label, avdtp::MessageType::Accept, h.signal);
        remote_seid_ = 0;          // (nothing left to close)
        go_on = false;
        break;
    default: {
        // Bad state: we're the one configuring (a sink that tries too is told no).
        const uint8_t e[] = {0x31};
        r = avdtp::message(h.label, avdtp::MessageType::Reject, h.signal, e);
    }
    }
    (void)::send(sig_, r.data(), r.size(), MSG_NOSIGNAL);
    return go_on;
}

std::optional<std::vector<uint8_t>> A2dpSource::ask(const avdtp::Packet& cmd) {
    const uint8_t mine = cmd[0] >> 4;
    if (::send(sig_, cmd.data(), cmd.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(cmd.size())) return std::nullopt;
    const int64_t end = nowMs() + kAnswerMs;
    for (int64_t now = nowMs(); now < end && !stopping_; now = nowMs()) {
        pollfd p[2] = {{sig_, POLLIN, 0}, {wake_read_, POLLIN, 0}};
        if (::poll(p, 2, static_cast<int>(end - now)) <= 0) continue;
        if (p[1].revents) return std::nullopt;
        uint8_t buf[1024];
        const ssize_t n = ::recv(sig_, buf, sizeof(buf), 0);
        if (n <= 0) return std::nullopt;
        const auto h = avdtp::parse(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
        if (!h) continue;
        if (h->type == avdtp::MessageType::Command) {
            if (!answer(*h)) return std::nullopt;
            continue;
        }
        if (h->label != mine) continue;
        if (h->type != avdtp::MessageType::Accept) return std::nullopt;
        return std::vector<uint8_t>(h->params.begin(), h->params.end());
    }
    return std::nullopt;
}

bool A2dpSource::setUp() {
    auto fail = [&](const char* why) { set(State::Ended, why); return false; };
    sig_ = hooks_.open_channel ? hooks_.open_channel() : -1;
    if (sig_ < 0) return fail("no signalling channel");
    const auto d = ask(avdtp::command(label_++, avdtp::Signal::Discover));
    if (!d) return fail("the sink didn't list its endpoints");
    std::optional<avdtp::Choice> choice;
    for (const auto& e : avdtp::parseDiscover(*d)) {
        if (!e.sink || e.media_type != 0 || e.in_use) continue;
        const auto caps = ask(avdtp::seidCommand(label_++, avdtp::Signal::GetCapabilities, e.seid));
        if (!caps) continue;
        const auto c = avdtp::parseCapabilities(*caps);
        if (!c.sbc) continue;
        if ((choice = avdtp::choose(*c.sbc))) { remote_seid_ = e.seid; break; }
    }
    if (!choice) return fail("no SBC endpoint to stream to");
    if (!ask(avdtp::setConfiguration(label_++, remote_seid_, avdtp::kLocalSeid, choice->codec_info))) {
        remote_seid_ = 0;
        return fail("the sink refused the configuration");
    }
    {
        std::lock_guard lk(m_);
        config_ = choice->config;
    }
    if (!ask(avdtp::seidCommand(label_++, avdtp::Signal::Open, remote_seid_))) return fail("the sink didn't open the stream");
    media_ = hooks_.open_channel();
    if (media_ < 0) return fail("no media channel");
    mtu_ = hooks_.mtu ? hooks_.mtu(media_) : 672;
    nonBlocking(media_);
    if (!ask(avdtp::seidCommand(label_++, avdtp::Signal::Start, remote_seid_))) return fail("the sink didn't start the stream");
    // What came before the stream ran is old: drop it.
    for (uint8_t junk[4096]; ::read(pcm_read_, junk, sizeof(junk)) > 0;) {}
    set(State::Streaming, "streaming");
    return true;
}

void A2dpSource::stream() {
    const sbc::Config c = config();
    sbc::Encoder enc(c);
    const int per = std::max(1, avdtp::framesPerPacket(mtu_, c.frameBytes()));
    const size_t packet_samples = static_cast<size_t>(c.samplesPerFrame()) * per;   // per channel
    const int nch = c.channels();
    std::vector<int16_t> pending;            // at the sink's rate, interleaved stereo
    std::vector<uint8_t> frames;
    std::vector<int16_t> frame_pcm(static_cast<size_t>(c.samplesPerFrame()) * nch);
    uint16_t seq = 0;
    uint32_t ts = 0;
    // Resampling (linear), when the sink's rate isn't the mixer's.
    const double step = static_cast<double>(pcm_rate_) / c.rate;
    double phase = 0;
    int16_t last[2] = {0, 0};
    bool have_last = false;
    std::vector<uint8_t> carry;              // a partial sample from the last read

    while (!stopping_) {
        pollfd p[3] = {{pcm_read_, POLLIN, 0}, {sig_, POLLIN, 0}, {wake_read_, POLLIN, 0}};
        if (::poll(p, 3, 1000) < 0 && errno != EINTR) break;
        if (p[2].revents) break;
        if (p[1].revents) {
            uint8_t buf[1024];
            const ssize_t n = ::recv(sig_, buf, sizeof(buf), 0);
            if (n <= 0) break;                                    // the sink went
            if (const auto h = avdtp::parse(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
                h && h->type == avdtp::MessageType::Command && !answer(*h))
                break;
        }
        if (!(p[0].revents & POLLIN)) continue;
        uint8_t raw[8192];
        const ssize_t n = ::read(pcm_read_, raw, sizeof(raw));
        if (n <= 0) continue;
        if (state_ != State::Streaming) { carry.clear(); continue; }   // paused: dropped
        carry.insert(carry.end(), raw, raw + n);
        const size_t whole = carry.size() / 4;
        const auto* in = reinterpret_cast<const int16_t*>(carry.data());
        if (step == 1.0) {
            for (size_t i = 0; i < whole; ++i) {
                if (nch == 2) { pending.push_back(in[2 * i]); pending.push_back(in[2 * i + 1]); }
                else pending.push_back(static_cast<int16_t>((in[2 * i] + in[2 * i + 1]) / 2));
            }
        } else {
            for (size_t i = 0; i < whole; ++i) {
                const int16_t cur[2] = {in[2 * i], in[2 * i + 1]};
                if (!have_last) { last[0] = cur[0]; last[1] = cur[1]; have_last = true; continue; }
                while (phase < 1.0) {
                    const auto mix = [&](int ch) { return static_cast<int16_t>(last[ch] + (cur[ch] - last[ch]) * phase); };
                    if (nch == 2) { pending.push_back(mix(0)); pending.push_back(mix(1)); }
                    else pending.push_back(static_cast<int16_t>((mix(0) + mix(1)) / 2));
                    phase += step;
                }
                phase -= 1.0;
                last[0] = cur[0];
                last[1] = cur[1];
            }
        }
        carry.erase(carry.begin(), carry.begin() + static_cast<long>(whole * 4));
        size_t used = 0;
        while (pending.size() - used >= packet_samples * nch) {
            frames.clear();
            for (int f = 0; f < per; ++f) {
                std::copy_n(pending.begin() + static_cast<long>(used), frame_pcm.size(), frame_pcm.begin());
                used += frame_pcm.size();
                enc.encodeFrame(frame_pcm, frames);
            }
            const auto pkt = avdtp::mediaPacket(seq++, ts, 0x46425831u /* "FBX1" */, static_cast<uint8_t>(per), frames);
            ts += static_cast<uint32_t>(packet_samples);
            // Full (the radio's behind): this packet is dropped, not queued
            // behind, so the sound stays near real time.
            (void)::send(media_, pkt.data(), pkt.size(), MSG_NOSIGNAL);
        }
        pending.erase(pending.begin(), pending.begin() + static_cast<long>(used));
    }
}

}  // namespace fbx::xserver
