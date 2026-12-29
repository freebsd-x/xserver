#include "xserver/aside.h"
#include "xserver/mic_input.h"

#include <sys/soundcard.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>

namespace fbx::xserver::mic {

namespace {

constexpr const char* kBuiltinPath = "/dev/dsp";
constexpr const char* kBuiltinName = "Built-in Microphone";
constexpr const char* kTestName = "Test Microphone";
constexpr uint32_t kTestRate = 16000;      // the test recordings'
constexpr int kSocketBuffer = 64 * 1024;   // ~2 s at 16 kHz mono: a slow reader loses, not waits

// One app's recording from a headset (the built-in ones run in their own threads).
struct Recording {
    UniqueFd fd;                    // the desktop's end of the socket
    std::string source;             // the source's path
    uint32_t rate, channels;
    Resampler resampler;
    std::vector<int16_t> out;
    Recording(UniqueFd f, std::string s, uint32_t from, uint32_t r, uint32_t c)
        : fd(std::move(f)), source(std::move(s)), rate(r), channels(c), resampler(from, r, c) {}
};

struct State {
    std::mutex m;
    std::vector<Source> sources;            // headsets', oldest first
    std::vector<std::unique_ptr<Recording>> recordings;
    std::vector<std::string> started;       // sources open now
    std::string chosen;                     // "" = automatic
    // The built-in recordings' threads: each ends when its socket's other end closes,
    // when `generation` changes (blocked, shut down), or when the source chosen changes.
    std::atomic<uint32_t> generation{0};
    std::atomic<int> builtin_running{0};
    std::atomic<bool> muted{false};
    std::atomic<bool> silent{false};
    bool test_mic = false;                         // FBX_TEST_MIC (a headless run's)
    std::deque<std::vector<int16_t>> test_recordings;   // the next recording's first
    std::function<void()> changed;
};


State& state() { static State& s = *new State; return s; }   // (never gone: the sound service ends after it)

void tellChanged() {
    State& s = state();
    std::function<void()> f;
    { std::lock_guard l(s.m); f = s.changed; }
    if (f) f();
}

// What automatic means now: the newest headset's, else the built-in one. (s.m held)
std::string defaultLocked(const State& s) {
    if (!s.chosen.empty()) {
        if (s.chosen == kBuiltinPath) return s.chosen;
        for (const auto& src : s.sources) if (src.path == s.chosen) return s.chosen;
    }
    return s.sources.empty() ? std::string(kBuiltinPath) : s.sources.back().path;
}

bool socketPair(UniqueFd& ours, UniqueFd& theirs) {
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return false;
    ours = UniqueFd(sv[0]);
    theirs = UniqueFd(sv[1]);
    const int size = kSocketBuffer;
    (void)::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    const int one = 1;
    (void)::setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    (void)::fcntl(sv[0], F_SETFL, ::fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    return true;
}

// Writes what fits; false once the app has closed its end.
bool send(int fd, const int16_t* samples, size_t count) {
    const ssize_t n = ::send(fd, samples, count * sizeof(int16_t), MSG_NOSIGNAL);
    if (n >= 0) return true;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;   // (full: these are lost)
}

bool otherEndClosed(int fd) {
    pollfd p{fd, 0, 0};   // (hang-up and errors are reported without being asked for)
    return ::poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR));
}

// The built-in microphone for one recording: /dev/dsp read at its format (the kernel's
// sound system converts and shares the device), written to its socket.
// `script`: a test recording (kTestRate mono) said first, in place of silence.
void builtinLoop(UniqueFd sock, uint32_t rate, uint32_t channels, uint32_t generation,
                 std::vector<int16_t> script) {
    State& s = state();
    ++s.builtin_running;
    std::vector<int16_t> said;   // the script, at this recording's rate and channels
    if (!script.empty()) Resampler(kTestRate, rate, channels).convert(script, said);
    size_t at = 0;
    UniqueFd dsp;
    if (!s.silent.load()) {
        dsp = UniqueFd(::open(kBuiltinPath, O_RDONLY | O_CLOEXEC));
        if (dsp) {
            int fmt = AFMT_S16_LE, ch = static_cast<int>(channels), sp = static_cast<int>(rate);
            if (::ioctl(dsp.get(), SNDCTL_DSP_SETFMT, &fmt) != 0 || fmt != AFMT_S16_LE ||
                ::ioctl(dsp.get(), SNDCTL_DSP_CHANNELS, &ch) != 0 || ch != static_cast<int>(channels) ||
                ::ioctl(dsp.get(), SNDCTL_DSP_SPEED, &sp) != 0)
                dsp = UniqueFd();
        }
    }
    const size_t block = rate / 50 * channels;                  // 20 ms
    std::vector<int16_t> buf(block);
    auto next = std::chrono::steady_clock::now();
    while (s.generation.load() == generation) {
        size_t got = block;
        if (dsp) {
            const ssize_t n = ::read(dsp.get(), buf.data(), block * sizeof(int16_t));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got = static_cast<size_t>(n) / sizeof(int16_t);
        } else {
            // Silence (after the test recording, if there is one), at the pace a device
            // would give it.
            std::fill(buf.begin(), buf.end(), int16_t{0});
            const size_t n = std::min(block, said.size() - std::min(at, said.size()));
            std::copy_n(said.begin() + static_cast<long>(at), n, buf.begin());
            at += n;
            next += std::chrono::milliseconds(20);
            std::this_thread::sleep_until(next);
        }
        {
            // A headset chosen meanwhile: this recording ends (the app opens again).
            std::lock_guard l(s.m);
            if (defaultLocked(s) != kBuiltinPath) break;
        }
        if (s.muted.load()) std::fill(buf.begin(), buf.begin() + static_cast<long>(got), int16_t{0});
        if (otherEndClosed(sock.get()) || !send(sock.get(), buf.data(), got)) break;
    }
    --s.builtin_running;
}

// A recording of `path` ended: the source stops when nobody records it. (s.m held;
// returns the stop to call once it's released.)
std::function<void()> stopIfUnusedLocked(State& s, const std::string& path) {
    for (const auto& r : s.recordings) if (r->source == path) return {};
    const auto it = std::find(s.started.begin(), s.started.end(), path);
    if (it == s.started.end()) return {};
    s.started.erase(it);
    for (const auto& src : s.sources) if (src.path == path) return src.stop;
    return {};
}

}  // namespace

void Resampler::convert(std::span<const int16_t> in, std::vector<int16_t>& out) {
    out.clear();
    if (in.empty()) return;
    const long n = static_cast<long>(in.size());
    if (!primed_) { last_ = in[0]; pos_ = -1; primed_ = true; }
    const double step = static_cast<double>(from_) / static_cast<double>(to_);
    // Places from -1 (the last block's last sample) up to, not including, n - 1.
    while (pos_ < static_cast<double>(n - 1)) {
        const long i = static_cast<long>(std::floor(pos_));
        const double frac = pos_ - static_cast<double>(i);
        const double a = i < 0 ? last_ : in[static_cast<size_t>(i)];
        const double b = in[static_cast<size_t>(i + 1)];
        const auto v = static_cast<int16_t>(std::lround(std::clamp(a + (b - a) * frac, -32768.0, 32767.0)));
        for (uint32_t c = 0; c < channels_; ++c) out.push_back(v);
        pos_ += step;
    }
    pos_ -= static_cast<double>(n);
    last_ = in[static_cast<size_t>(n - 1)];
}

void addSource(Source src) noexcept {
    State& s = state();
    {
        std::lock_guard l(s.m);
        std::erase_if(s.sources, [&](const Source& o) { return o.path == src.path; });
        std::cout << "[mic] input " << src.name << " (" << src.path << ") there\n";
        s.sources.push_back(std::move(src));
    }
    tellChanged();
}

void removeSource(const std::string& path) noexcept {
    State& s = state();
    std::function<void()> stop;
    {
        std::lock_guard l(s.m);
        std::erase_if(s.recordings, [&](const auto& r) { return r->source == path; });   // (their sockets close)
        stop = stopIfUnusedLocked(s, path);
        std::erase_if(s.sources, [&](const Source& o) { return o.path == path; });
    }
    if (stop) stop();
    std::cout << "[mic] input " << path << " gone\n";
    tellChanged();
}

void deliver(const std::string& path, std::span<const int16_t> mono, uint32_t rate) noexcept {
    State& s = state();
    const bool muted = s.muted.load();
    std::function<void()> stop;
    {
        std::lock_guard l(s.m);
        bool ended = false;
        for (auto& r : s.recordings) {
            if (r->source != path) continue;
            (void)rate;   // (each recording's resampler was made for the source's rate, Source::rate)
            r->resampler.convert(mono, r->out);
            if (muted) std::fill(r->out.begin(), r->out.end(), int16_t{0});   // (all of it: the
                                                                             // converter blends in the last block)
            if (otherEndClosed(r->fd.get()) || !send(r->fd.get(), r->out.data(), r->out.size())) { r->fd = UniqueFd(); ended = true; }
        }
        if (ended) {
            std::erase_if(s.recordings, [](const auto& r) { return !r->fd; });
            stop = stopIfUnusedLocked(s, path);
        }
    }
    if (stop) stop();
}

shared::AudioInputReply open(const shared::AudioInputRequest& req, const std::string& app, UniqueFd& out) noexcept {
    using St = shared::AudioInputStatus;
    shared::AudioInputReply r{};
    const uint32_t rate = req.sample_rate_ == 0 ? 16000u : std::clamp(req.sample_rate_, 8000u, 48000u);
    const uint32_t channels = req.channels_ == 2 ? 2u : 1u;
    r.sample_rate_ = rate;
    r.channels_ = channels;
    State& s = state();
    UniqueFd ours, theirs;
    if (!socketPair(ours, theirs)) { r.status_ = static_cast<uint32_t>(St::Failed); return r; }

    std::string path, name;
    std::vector<int16_t> script;   // a test recording's, for the built-in input
    std::function<bool()> start;
    bool start_needed = false;
    uint32_t source_rate = 8000;
    {
        std::lock_guard l(s.m);
        path = defaultLocked(s);
        name = s.test_mic ? kTestName : kBuiltinName;
        if (s.test_mic && path == kBuiltinPath && !s.test_recordings.empty()) {
            script = std::move(s.test_recordings.front());
            s.test_recordings.pop_front();
        }
        for (const auto& src : s.sources)
            if (src.path == path) {
                name = src.name;
                start = src.start;
                source_rate = src.rate;
                start_needed = std::find(s.started.begin(), s.started.end(), path) == s.started.end();
            }
    }
    std::strncpy(r.name_, name.c_str(), sizeof(r.name_) - 1);
    std::strncpy(r.path_, path.c_str(), sizeof(r.path_) - 1);

    if (path == kBuiltinPath) {
        aside(builtinLoop, std::move(ours), rate, channels, s.generation.load(), std::move(script));
    } else {
        // A headset's: its voice link opened for the first recording of it.
        if (start_needed && !(start && start())) { r.status_ = static_cast<uint32_t>(St::Failed); return r; }
        std::lock_guard l(s.m);
        if (start_needed) s.started.push_back(path);
        s.recordings.push_back(std::make_unique<Recording>(std::move(ours), path, source_rate, rate, channels));
    }
    std::cout << "[mic] " << (app.empty() ? std::string("?") : app) << " records from " << name << " at " << rate << " Hz\n";
    out = std::move(theirs);
    r.status_ = static_cast<uint32_t>(St::Ok);
    return r;
}

std::vector<Listed> inputs() noexcept {
    State& s = state();
    std::lock_guard l(s.m);
    const std::string def = defaultLocked(s);
    std::vector<Listed> v{{kBuiltinPath, s.test_mic ? kTestName : kBuiltinName, def == kBuiltinPath, s.chosen == kBuiltinPath}};
    for (const auto& src : s.sources) v.push_back({src.path, src.name, def == src.path, s.chosen == src.path});
    return v;
}

void setDefault(const std::string& path) noexcept {
    State& s = state();
    std::vector<std::function<void()>> stops;
    {
        std::lock_guard l(s.m);
        s.chosen = path;
        // Recordings of a headset not chosen any more end (the apps open again, and get
        // the one chosen); the built-in ones see it themselves.
        const std::string def = defaultLocked(s);
        std::vector<std::string> paths;
        for (const auto& r : s.recordings) if (r->source != def) paths.push_back(r->source);
        std::erase_if(s.recordings, [&](const auto& r) { return r->source != def; });
        for (const auto& p : paths) if (auto stop = stopIfUnusedLocked(s, p)) stops.push_back(std::move(stop));
    }
    for (auto& stop : stops) stop();
    tellChanged();
}

void onChanged(std::function<void()> f) noexcept {
    State& s = state();
    std::lock_guard l(s.m);
    s.changed = std::move(f);
}

std::string defaultPath() noexcept {
    State& s = state();
    std::lock_guard l(s.m);
    return defaultLocked(s);
}

void setMuted(bool muted) noexcept { state().muted.store(muted); }

void blocked() noexcept { stopAll(); }

void setSilent() noexcept { state().silent.store(true); }

void setTestRecordings(const std::vector<std::string>& paths) noexcept {
    State& s = state();
    std::deque<std::vector<int16_t>> recordings;
    for (const auto& p : paths) {
        std::ifstream f(p, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(f)), {});
        std::vector<int16_t> samples(bytes.size() / sizeof(int16_t));
        std::memcpy(samples.data(), bytes.data(), samples.size() * sizeof(int16_t));
        std::cout << "[mic] test recording " << p << ": "
                  << (f ? std::to_string(samples.size() / kTestRate) + " s" : std::string("couldn't be read")) << "\n";
        recordings.push_back(std::move(samples));
    }
    std::lock_guard l(s.m);
    s.test_mic = !paths.empty();
    s.test_recordings = std::move(recordings);
}

void stopAll() noexcept {
    State& s = state();
    ++s.generation;
    std::vector<std::function<void()>> stops;
    {
        std::lock_guard l(s.m);
        s.recordings.clear();
        for (const auto& p : s.started)
            for (const auto& src : s.sources) if (src.path == p && src.stop) stops.push_back(src.stop);
        s.started.clear();
    }
    for (auto& stop : stops) stop();
}

}  // namespace fbx::xserver::mic
