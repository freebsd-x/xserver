#include "xserver/recorder.h"

#include "xserver/audio_service.h"
#include "xserver/drm_device.h"
#include "xserver/mic_input.h"
#include "xserver/privacy_service.h"
#include "xserver/peer_identity.h"
#include "xserver/end_later.h"
#include "xserver/spawn_util.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <iostream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fbx::xserver {

using record::Kind;
using record::Message;
using shared::CaptureWhat;

namespace {

constexpr int64_t  kEvery = 33'333;                      // 30 pictures a second at most
constexpr uint64_t kRoomNeeded = 512ull << 20;           // the disk is as good as full

int64_t now() noexcept {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000ll + t.tv_nsec / 1000;
}

const Window* windowOf(const WindowStack& stack, uint32_t id) noexcept {
    for (const Window* w : stack.allWindows()) if (w->surface_id_ == id) return w;
    return nullptr;
}

// The desktop's microphone (mic_input.h): the input in use, a headset's too, stereo at
// `rate`; muted with MicMute; it ends (xrecord goes on without it) when the microphone
// is blocked or the headset goes. Empty, and why, if it can't be had.
UniqueFd openMicrophone(uint32_t rate, std::string& why) {
    if (PrivacyService::micBlocked()) { why = "The microphone is blocked in Privacy settings."; return {}; }
    shared::AudioInputRequest req{};
    req.sample_rate_ = rate;
    req.channels_ = 2;
    UniqueFd fd;
    const auto r = mic::open(req, "Screen recording", fd);
    if (r.status_ != static_cast<uint32_t>(shared::AudioInputStatus::Ok) || !fd || r.sample_rate_ != rate || r.channels_ != 2) {
        why = "The microphone couldn't be opened.";
        return {};
    }
    (void)::fcntl(fd.get(), F_SETFL, ::fcntl(fd.get(), F_GETFL) | O_NONBLOCK);   // (xrecord polls it)
    return fd;
}

}  // namespace

size_t outputOf(const CaptureWhat& what, const WindowStack& stack) noexcept {
    if (what.part_ != CaptureWhat::Window) return what.output_idx_;
    const Window* w = windowOf(stack, what.surface_id_);
    return w ? w->output_idx_ : 0;
}

std::optional<VulkanCompositor::Part> partOf(const CaptureWhat& what, const WindowStack& stack, uint32_t width, uint32_t height, float scale) {
    float x = 0, y = 0, w = static_cast<float>(width) / scale, h = static_cast<float>(height) / scale;
    if (what.part_ == CaptureWhat::Window) {
        const Window* win = windowOf(stack, what.surface_id_);
        if (!win || win->is_minimized_) return std::nullopt;
        // (Where it is, and how large, is without the shadow another kind of program draws.)
        const bool geom = win->geom_w_ > 0 && win->geom_h_ > 0;
        const xkit::Offset at = stack.windowOrigin(win->surface_id_);
        x = at.x_ - stack.outputLeft(win->output_idx_);
        y = at.y_ - win->barAbove();
        w = geom ? static_cast<float>(win->geom_w_) : win->size_.width_;
        h = (geom ? static_cast<float>(win->geom_h_) : win->size_.height_) + win->barAbove();
    } else if (what.part_ == CaptureWhat::Area) {
        if (!std::isfinite(what.x_) || !std::isfinite(what.y_) || !std::isfinite(what.w_) || !std::isfinite(what.h_)) return std::nullopt;
        x = what.x_; y = what.y_; w = what.w_; h = what.h_;
    }
    const auto in = [scale](float v, uint32_t most) { return static_cast<uint32_t>(std::clamp(std::round(v * scale), 0.0f, static_cast<float>(most))); };
    const uint32_t x0 = in(x, width), y0 = in(y, height), x1 = in(x + w, width), y1 = in(y + h, height);
    if (x1 < x0 + 2 || y1 < y0 + 2) return std::nullopt;
    return VulkanCompositor::Part{x0, y0, x1 - x0, y1 - y0};
}

void drawOver(uint8_t* to, uint32_t w, uint32_t h, const uint32_t* from, uint32_t stride, uint32_t size, int32_t x, int32_t y) noexcept {
    for (int32_t r = std::max(0, -y); r < static_cast<int32_t>(size) && y + r < static_cast<int32_t>(h); ++r)
        for (int32_t c = std::max(0, -x); c < static_cast<int32_t>(size) && x + c < static_cast<int32_t>(w); ++c) {
            const uint32_t p = from[static_cast<size_t>(r) * stride + static_cast<size_t>(c)], a = p >> 24;
            if (a == 0) continue;
            uint8_t* at = to + (static_cast<size_t>(y + r) * w + static_cast<size_t>(x + c)) * 4;
            for (int i = 0; i < 3; ++i) at[i] = static_cast<uint8_t>(std::min(255u, ((p >> (8 * i)) & 0xFF) + at[i] * (255 - a) / 255));
        }
}

UniqueFd newCapture(const char* folder, const char* name, const char* end, std::string& path) {
    const char* home = std::getenv("HOME");
    std::string dir = home && *home ? home : "/tmp";
    for (const char* at = folder; *at;) {                // each folder of it, if it isn't there
        const char* slash = std::strchr(at, '/');
        dir += "/" + (slash ? std::string(at, slash) : std::string(at));
        ::mkdir(dir.c_str(), 0755);
        at = slash ? slash + 1 : at + std::strlen(at);
    }
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char when[32];
    std::strftime(when, sizeof(when), "%Y%m%d-%H%M%S", &tm);
    for (int i = 1; i < 100; ++i) {
        path = dir + "/" + name + "-" + when + (i > 1 ? "-" + std::to_string(i) : "") + end;
        UniqueFd fd(::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        if (fd || errno != EEXIST) return fd;
    }
    return {};
}

Recorder::~Recorder() {
    AudioService::getInstance().setListener(nullptr);
    if (starting_.joinable()) starting_.join();
    if (const pid_t pid = pid_.load(); pid > 0) { ::kill(pid, SIGKILL); (void)::waitpid(pid, nullptr, 0); }
    if (slots_) ::munmap(slots_, static_cast<size_t>(plan_.slot_bytes) * record::kSlots);
}

Recorder::State Recorder::state() const {
    State s{};
    s.state_ = state_;
    if (state_ != State::None) s.seconds_ = static_cast<uint32_t>(std::max<int64_t>(0, (ended_us_ ? ended_us_ : now()) - plan_.start_us) / 1'000'000);
    else {
        std::strncpy(s.why_, why_.c_str(), sizeof(s.why_) - 1);
        std::strncpy(s.path_, path_.c_str(), sizeof(s.path_) - 1);
    }
    return s;
}

void Recorder::refuse(const std::string& why) {
    why_ = why;
    path_.clear();
    std::cout << "[Recorder] " << why << "\n";
    tell_(state());
}

bool Recorder::send(const Message& m, size_t size) noexcept {
    std::lock_guard lock(socket_mutex_);
    return socket_ && ::send(socket_.get(), &m, size, MSG_DONTWAIT | MSG_NOSIGNAL | MSG_EOR) == static_cast<ssize_t>(size);
}

void Recorder::hear(std::span<const int16_t> pcm) noexcept {
    Message m;
    m.kind = Kind::Sound;
    m.us = now();
    for (; !pcm.empty(); pcm = pcm.subspan(m.count * 2)) {
        m.count = static_cast<uint32_t>(std::min<size_t>(pcm.size() / 2, record::kSoundFrames));
        if (m.count == 0) return;
        std::copy_n(pcm.begin(), m.count * 2, m.pcm);
        (void)send(m, sizeof(m));                       // (if it can't keep up, a gap)
    }
}

void Recorder::start(const CaptureWhat& what, VulkanCompositor& comp, const WindowStack& stack) {
    if (state_ != State::None) return;
    const size_t out = outputOf(what, stack);
    if (out >= comp.outputCount()) return refuse("That display isn't there any more.");
    const uint32_t width = comp.outputWidth(out), height = comp.outputHeight(out);
    const auto part = partOf(what, stack, width, height, stack.getOutputScale(out));
    if (!part) return refuse("There's nothing there to record.");

    const auto size = record::videoSize(part->w, part->h);
    const uint32_t rate = what.sound_ || what.microphone_ ? AudioService::getInstance().sampleRate() : 0;
    UniqueFd microphone;
    std::string why;
    if (what.microphone_ && !(microphone = openMicrophone(rate, why))) return refuse(why);

    const uint32_t slot = width * height * 4;
    const size_t all = static_cast<size_t>(slot) * record::kSlots;
    UniqueFd memory(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    int pair[2] = {-1, -1};
    if (!memory || ::ftruncate(memory.get(), static_cast<off_t>(all)) != 0 || ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return refuse("There isn't enough memory to record.");
    UniqueFd ours(pair[0]), theirs(pair[1]);
    const int room = 512 << 10;
    for (const int s : pair) for (const int o : {SO_SNDBUF, SO_RCVBUF}) (void)::setsockopt(s, SOL_SOCKET, o, &room, sizeof(room));
    void* slots = ::mmap(nullptr, all, PROT_READ | PROT_WRITE, MAP_SHARED, memory.get(), 0);
    if (slots == MAP_FAILED) return refuse("There isn't enough memory to record.");

    std::string path;
    UniqueFd file = newCapture("Videos/Captures", "recording", ".mp4", path);
    struct statvfs disk{};
    if (!file) { ::munmap(slots, all); return refuse("The video's file couldn't be made in Videos/Captures."); }
    if (::fstatvfs(file.get(), &disk) == 0 && static_cast<uint64_t>(disk.f_bavail) * disk.f_frsize < kRoomNeeded) {
        ::munmap(slots, all);
        ::unlink(path.c_str());
        return refuse("The disk is nearly full.");
    }

    plan_ = {size.w, size.h, slot, rate, microphone.isValid(), now()};
    // Past the numbers they get there, so that none is written over.
    const auto high = [](const UniqueFd& fd) { return UniqueFd(fd ? ::fcntl(fd.get(), F_DUPFD_CLOEXEC, 10) : -1); };
    const std::string program = spawn::firstExecutable({peer::ownDirectory() + "xrecord", "/usr/local/bin/xrecord"});
    if (program.empty()) { ::munmap(slots, all); ::unlink(path.c_str()); return refuse("The program that makes videos (xrecord) is missing."); }
    // Started on a thread of its own: its fds are closed there once it has them, so if it
    // can't start, the socket ends, and it's over as if it had stopped (read()).
    if (starting_.joinable()) starting_.join();
    pid_ = -1;
    starting_ = std::thread([this, program, a = high(file), b = high(theirs), c = high(memory), d = high(microphone),
                             args = std::vector<std::string>{std::to_string(plan_.w), std::to_string(plan_.h), std::to_string(slot), std::to_string(rate),
                                                             plan_.mic ? "1" : "0", std::to_string(plan_.start_us)}] {
        spawn::Options o;
        o.stdin_fd = a.get();
        o.stdout_fd = b.get();
        o.third_fd = c.get();
        o.fourth_fd = d.get();
        pid_ = spawn::start(program, "xrecord", args, o);
    });

    what_ = what;
    slots_ = static_cast<uint8_t*>(slots);
    path_ = path;
    why_.clear();
    std::fill(std::begin(free_), std::end(free_), true);
    first_ = true;
    wanted_ = false;
    due_us_ = looked_us_ = ended_us_ = 0;
    { std::lock_guard lock(socket_mutex_); socket_ = std::move(ours); }
    state_ = State::Recording;
    if (what.sound_) AudioService::getInstance().setListener([this](std::span<const int16_t> pcm) { hear(pcm); });
    std::cout << "[Recorder] Recording " << plan_.w << "x" << plan_.h << (rate ? " with sound" : "") << " to " << path_ << "\n";
    tell_(state());
}

void Recorder::end(const std::string& why) {
    if (state_ != State::Recording) return;
    AudioService::getInstance().setListener(nullptr);
    why_ = why;
    ended_us_ = now();
    Message m;
    m.kind = Kind::Stop;
    m.us = ended_us_;
    state_ = State::Finishing;
    if (!send(m, record::kHead)) ::shutdown(socket_.get(), SHUT_WR);      // (full: it ends when it has read that)
    tell_(state());
}

void Recorder::over(bool made) {
    AudioService::getInstance().setListener(nullptr);
    { std::lock_guard lock(socket_mutex_); socket_ = UniqueFd{}; }
    if (starting_.joinable()) starting_.join();     // (done by now, all but always)
    spawn::endLater(pid_.exchange(-1));
    ::munmap(slots_, static_cast<size_t>(plan_.slot_bytes) * record::kSlots);
    slots_ = nullptr;
    if (!made) {
        // What's written can be played up to there, if it came that far.
        struct stat st{};
        if (::stat(path_.c_str(), &st) == 0 && st.st_size > 64 << 10) why_ = "The recording broke off: the video ends early.";
        else { ::unlink(path_.c_str()); path_.clear(); why_ = "The video couldn't be made."; }
    }
    state_ = State::None;
    std::cout << "[Recorder] " << (path_.empty() ? "Nothing saved" : "Saved " + path_) << (why_.empty() ? "" : ": " + why_) << "\n";
    tell_(state());
}

void Recorder::read() {
    for (;;) {
        Message m;
        const ssize_t n = ::recv(socket_.get(), &m, sizeof(m), MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n < static_cast<ssize_t>(record::kHead)) return over(false);                 // it's gone
        if (m.kind == Kind::Free && m.slot < record::kSlots) free_[m.slot] = true;
        else if (m.kind == Kind::Done) return over(state_ == State::Finishing);
        else if (m.kind == Kind::Failed) return over(false);
    }
}

void Recorder::tick(VulkanCompositor& comp, const WindowStack& stack, const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool secret) {
    if (state_ == State::None) {
        if (!comp.grabbing()) return;
        (void)comp.takeGrab();                           // the last one's, wanted no more
        comp.endGrabs();
        return;
    }
    read();
    if (state_ == State::Finishing && now() - ended_us_ > 30'000'000) return over(false);
    if (state_ != State::Recording) return;
    if (secret) return end("Recording ended when the screen was locked.");

    const size_t out = outputOf(what_, stack);
    const float scale = stack.getOutputScale(out);
    if (const auto got = comp.takeGrab()) {
        const auto slot = std::find(std::begin(free_), std::end(free_), true);
        if (slot != std::end(free_)) {
            Message m;
            m.kind = Kind::Picture;
            m.slot = static_cast<uint32_t>(slot - std::begin(free_));
            m.w = got->w;
            m.h = got->h;
            m.us = grabbed_us_;
            uint8_t* to = slots_ + static_cast<size_t>(m.slot) * plan_.slot_bytes;
            std::memcpy(to, got->pixels, static_cast<size_t>(m.w) * m.h * 4);
            // The pointer is the display's own, over what's drawn.
            if (const auto p = drm ? drm->cursorPicture() : std::nullopt)
                drawOver(to, m.w, m.h, p->pixels, p->stride, p->size, pointer_at_x_ - p->hot_x, pointer_at_y_ - p->hot_y);
            if (send(m, record::kHead)) *slot = false;
        }
    }

    const int64_t t = now();
    if (t - looked_us_ > 2'000'000) {
        looked_us_ = t;
        struct statvfs disk{};
        if (::statvfs(path_.c_str(), &disk) == 0 && static_cast<uint64_t>(disk.f_bavail) * disk.f_frsize < kRoomNeeded) return end("Recording ended: the disk is nearly full.");
    }
    const bool moved = drm && (std::abs(cursor_x - pointer_x_) >= 1 || std::abs(cursor_y - pointer_y_) >= 1);
    wanted_ = wanted_ || drawn || moved || first_;
    if (!wanted_ || t < due_us_ || comp.grabbing()) return;
    if (what_.part_ == CaptureWhat::Window && !windowOf(stack, what_.surface_id_)) return end("Recording ended when the window was closed.");
    if (out >= comp.outputCount()) return end("Recording ended: the display is gone.");
    const auto part = partOf(what_, stack, comp.outputWidth(out), comp.outputHeight(out), scale);
    if (!part || static_cast<uint64_t>(part->w) * part->h * 4 > plan_.slot_bytes) return;            // minimized, say: it's as it was
    if (std::none_of(std::begin(free_), std::end(free_), [](bool f) { return f; })) return;         // xrecord can't keep up
    if (!comp.startGrab(out, *part)) return;
    pointer_x_ = cursor_x;
    pointer_y_ = cursor_y;
    pointer_at_x_ = static_cast<int32_t>((cursor_x - stack.outputLeft(out)) * scale) - static_cast<int32_t>(part->x);
    pointer_at_y_ = static_cast<int32_t>(cursor_y * scale) - static_cast<int32_t>(part->y);
    grabbed_us_ = t;
    due_us_ = std::max(due_us_ + kEvery, t - kEvery);
    first_ = wanted_ = false;
}

}  // namespace fbx::xserver
