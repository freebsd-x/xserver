#include "xserver/hfp_gateway.h"

#include <system_error>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <iostream>

namespace fbx::xserver::hfp {

namespace {

constexpr size_t kJudgeBytes = 1600;      // 0.1 s at 8 kHz, 16-bit
constexpr double kSilence = 64.0;         // a mean step below this isn't speech to judge by
constexpr size_t kOrderSamples = 8000;    // 1 s of speech to tell the byte order by

void sendAll(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        const ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        off += static_cast<size_t>(n);
    }
}

}  // namespace

// ── SampleAligner ───────────────────────────────────────────────────────────

bool SampleAligner::shiftWanted() const {
    // The mean step between neighbouring samples, read as now (0) and a byte on (1).
    double step[2] = {0, 0};
    size_t count[2] = {0, 0};
    for (size_t o = 0; o < 2; ++o)
        for (size_t i = o + 2; i + 1 < pending_.size(); i += 2) {
            step[o] += std::abs(sampleAt(i, big_) - sampleAt(i - 2, big_));
            ++count[o];
        }
    for (int o = 0; o < 2; ++o) if (count[o]) step[o] /= static_cast<double>(count[o]);
    if (std::max(step[0], step[1]) < kSilence) return false;   // silence: nothing to tell by
    // At first the smoother; later only a clearly smoother one (read the wrong way,
    // speech is many times rougher).
    return decided_ ? step[1] * 3 < step[0] : step[1] < step[0];
}

void SampleAligner::judgeOrder() {
    // As read now (from byte 0), and the twin: the other order from byte 1.
    for (size_t o = 0; o < 2; ++o) {
        const bool big = o ? !big_ : big_;
        double& sum = o ? twin_ : own_;
        for (size_t i = o + 4; i + 1 < pending_.size(); i += 2)
            sum += std::abs(sampleAt(i, big) - 2 * sampleAt(i - 2, big) + sampleAt(i - 4, big));
    }
    judged_ += pending_.size() / 2;
    if (judged_ < kOrderSamples) return;
    order_decided_ = true;
    const bool other = twin_ < own_;
    if (other) {
        pending_.erase(pending_.begin());
        offset_ ^= 1;
        big_ = !big_;
    }
    const double mine = other ? twin_ : own_, theirs = other ? own_ : twin_;
    std::cout << "[hfp] Voice samples: " << (big_ ? "big" : "little") << "-endian, from byte " << offset_
              << " (the other order a byte on is " << static_cast<int>(mine > 0 ? 100.0 * (theirs - mine) / mine : 0.0)
              << "% rougher)\n";
}

void SampleAligner::feed(std::span<const uint8_t> bytes, std::vector<int16_t>& out) {
    pending_.insert(pending_.end(), bytes.begin(), bytes.end());
    if (pending_.size() < kJudgeBytes) return;
    const bool loud = [&] {
        for (size_t i = 0; i + 1 < pending_.size(); i += 2)
            if (std::abs(sampleAt(i, big_)) > 256) return true;
        return false;
    }();
    if (shiftWanted()) {
        pending_.erase(pending_.begin());   // one byte dropped: the other reading from here on
        offset_ ^= 1;
    }
    if (loud) decided_ = true;
    if (loud && !order_decided_) judgeOrder();
    size_t i = 0;
    for (; i + 1 < pending_.size(); i += 2) out.push_back(static_cast<int16_t>(sampleAt(i, big_)));
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<long>(i));
}

// ── Gateway ─────────────────────────────────────────────────────────────────

bool Gateway::start() {
    if (running_.load()) return true;
    if (::pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) return false;
    running_ = true;
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error& e) {
        std::cerr << "[HFP] It couldn't be started: " << e.what() << "\n";
        stop();
        return false;
    }
    return true;
}

void Gateway::stop() {
    // (Ended by itself, as with headphones that have no microphone: its pipe is still open.)
    if (running_.exchange(false)) wake();
    if (thread_.joinable()) thread_.join();
    for (int& fd : wake_) if (fd >= 0) { ::close(fd); fd = -1; }
}

void Gateway::wake() {
    if (wake_[1] >= 0) { const char c = 1; (void)::write(wake_[1], &c, 1); }
}

void Gateway::wantVoice(bool on) {
    want_voice_ = on;
    wake();
}

void Gateway::voiceRecognition(bool on) {
    {
        std::lock_guard l(out_m_);
        out_ += AudioGateway{}.voiceRecognition(on);
    }
    wake();
}

void Gateway::run() {
    const int control = hooks_.open_control ? hooks_.open_control() : -1;
    if (control < 0) {
        running_ = false;
        if (hooks_.ended) hooks_.ended();
        return;
    }
    AudioGateway ag;
    SampleAligner aligner;
    int voice = -1;
    std::vector<int16_t> samples;
    bool closed = false;
    while (running_.load() && !closed) {
        // The voice link as asked for (opening it blocks this thread a moment: the
        // control channel's commands wait, which headsets allow).
        if (want_voice_.load() && voice < 0 && connected_.load()) {
            voice = hooks_.open_voice ? hooks_.open_voice() : -1;
            if (voice < 0) {
                want_voice_ = false;
                if (hooks_.voice_failed) hooks_.voice_failed();
            } else {
                aligner = SampleAligner{};
            }
        } else if (!want_voice_.load() && voice >= 0) {
            ::close(voice);
            voice = -1;
        }
        {
            std::string out;
            { std::lock_guard l(out_m_); out.swap(out_); }
            if (!out.empty() && connected_.load()) sendAll(control, out);
        }
        pollfd p[3] = {{control, POLLIN, 0}, {wake_[0], POLLIN, 0}, {voice, POLLIN, 0}};
        if (::poll(p, voice >= 0 ? 3 : 2, 1000) < 0 && errno != EINTR) break;
        if (p[1].revents & POLLIN) { char b[64]; while (::read(wake_[0], b, sizeof(b)) > 0) {} }
        if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char b[512];
            const ssize_t n = ::recv(control, b, sizeof(b), 0);
            if (n <= 0) { closed = true; break; }
            const std::string reply = ag.feed(std::string_view(b, static_cast<size_t>(n)));
            if (!reply.empty()) sendAll(control, reply);
            for (const Event& e : ag.takeEvents()) {
                if (e.kind == Event::Connected) connected_ = true;
                if (hooks_.event) hooks_.event(e);
            }
        }
        if (voice >= 0 && (p[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t b[1024];
            const ssize_t n = ::recv(voice, b, sizeof(b), 0);
            if (n <= 0) {
                ::close(voice);
                voice = -1;
                if (want_voice_.exchange(false) && hooks_.voice_failed) hooks_.voice_failed();
            } else {
                samples.clear();
                aligner.feed(std::span<const uint8_t>(b, static_cast<size_t>(n)), samples);
                if (!samples.empty() && hooks_.samples) hooks_.samples(samples);
            }
        }
    }
    if (voice >= 0) ::close(voice);
    ::close(control);
    connected_ = false;
    if (closed && hooks_.ended) hooks_.ended();
}

}  // namespace fbx::xserver::hfp
