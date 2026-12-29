#include "xserver/aside.h"
#include "xserver/screenshot_service.h"

#include "xserver/app_settings.h"
#include "xserver/clipboard_service.h"
#include "xserver/compositor_state.h"
#include "xserver/peer_identity.h"
#include "xserver/xbus_reply.h"
#include "xserver/lock_service.h"
#include "xserver/login_service.h"
#include "xserver/user_services.h"

#include <chrono>
#include <algorithm>
#include <mutex>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <png.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage& msg);

namespace {

using shared::CaptureWhat;
using shared::ScreenshotOpcode;

constexpr const char* kName = "com.freebsdx.Screenshot";

template <class T>
void tellShell(ScreenshotOpcode op, const T& what) {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &what, sizeof(what));
    (void)SendToShell(m);
}

void tellTaken(const std::string& path) {
    shared::ScreenshotResponse r{};
    r.success_ = path.empty() ? 0u : 1u;
    std::strncpy(r.path_, path.c_str(), sizeof(r.path_) - 1);
    tellShell(ScreenshotOpcode::ScreenshotTaken, r);
}

// XRGB8888 rows of `stride` bytes as a PNG; nothing if it can't be.
std::string pngOf(const uint8_t* pixels, uint32_t w, uint32_t h, size_t stride) {
    std::string out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!info) { png_destroy_write_struct(&png, nullptr); return {}; }
    if (setjmp(png_jmpbuf(png))) { png_destroy_write_struct(&png, &info); return {}; }
    png_set_write_fn(png, &out, [](png_structp p, png_bytep data, png_size_t n) {
        static_cast<std::string*>(png_get_io_ptr(p))->append(reinterpret_cast<const char*>(data), n);
    }, nullptr);
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 4);                    // (half the time of 6, a tenth larger)
    png_write_info(png, info);
    png_set_filler(png, 0, PNG_FILLER_AFTER);
    png_set_bgr(png);
    for (uint32_t y = 0; y < h; ++y) png_write_row(png, pixels + y * stride);
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return out;
}

bool writeAll(int fd, const std::string& data) {
    for (size_t at = 0; at < data.size();) {
        const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += static_cast<size_t>(n);
    }
    return true;
}

// What was drawn last, in memory of its own.
struct Frame {
    uint8_t* pixels = nullptr;
    size_t size = 0;
    shared::ScreencopyFrameInfo info{};
    Frame(VulkanCompositor& comp, size_t output) {
        auto got = comp.captureToShm(output);
        if (!got) return;
        const UniqueFd fd(got->first);
        info = got->second;
        size = static_cast<size_t>(info.stride_) * info.height_;
        void* p = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd.get(), 0);
        pixels = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    }
    ~Frame() { if (pixels) ::munmap(pixels, size); }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
};

bool secret() { return LockService::isLocked() || LoginService::isGreeterActive(); }

}  // namespace

ScreenshotService& ScreenshotService::getInstance() noexcept {
    static ScreenshotService instance;
    return instance;
}

Recorder& ScreenshotService::recorder() {
    if (!recorder_) recorder_ = std::make_unique<Recorder>([](const shared::ScreenshotRecordingState& s) {
        tellShell(ScreenshotOpcode::RecordingChanged, s);
        if (s.state_ == shared::ScreenshotRecordingState::None && s.path_[0]) CapturesService::added();
    });
    return *recorder_;
}

void ScreenshotService::showBar(uint32_t part) noexcept {
    if (secret()) return;
    tellShell(ScreenshotOpcode::CaptureBar, part);
}

void ScreenshotService::captureFullScreen() noexcept { take(CaptureWhat{}); }

// Saves what was taken (a part of a frame: XRGB8888, `stride` a row), off the event loop.
static void save(std::shared_ptr<const std::vector<uint8_t>> pixels, uint32_t w, uint32_t h, size_t stride) {
    aside([pixels, w, h, stride] {                    // (a large one takes half a second)
        const std::string png = pngOf(pixels->data(), w, h, stride);
        std::string path;
        const UniqueFd fd = png.empty() ? UniqueFd{} : newCapture("Pictures/Screenshots", "screenshot", ".png", path);
        if (!fd || !writeAll(fd.get(), png)) {
            if (fd) ::unlink(path.c_str());
            std::cerr << "[Screenshot] It couldn't be saved\n";
            return tellTaken({});
        }
        ClipboardService::setPicture(png);
        std::cout << "[Screenshot] Saved " << path << "\n";
        CapturesService::added();
        tellTaken(path);
    });
}

// The GPU copies it while the desktop goes on, and tick() picks it up: waiting for it here
// (captureToShm waits for everything drawn) held the desktop still for 0.2-0.4 s.
void ScreenshotService::take(const CaptureWhat& what) noexcept {
    if (!comp_ || !stack_ || secret()) return tellTaken({});
    const size_t out = outputOf(what, *stack_);
    if (out >= comp_->outputCount()) return tellTaken({});
    const auto part = partOf(what, *stack_, comp_->outputWidth(out), comp_->outputHeight(out), stack_->getOutputScale(out));
    if (!part) return tellTaken({});
    if (!taking_ && comp_->startGrab(out, *part, VulkanCompositor::kForScreenshot)) {
        taking_ = true;
        return;
    }
    // (One on its way already, or the GPU couldn't: as before, waiting for it.)
    const Frame frame(*comp_, out);
    if (!frame.pixels) return tellTaken({});
    const size_t stride = frame.info.stride_;
    auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(part->h) * part->w * 4);
    for (uint32_t y = 0; y < part->h; ++y)
        std::memcpy(pixels->data() + static_cast<size_t>(y) * part->w * 4,
                    frame.pixels + static_cast<size_t>(part->y + y) * stride + static_cast<size_t>(part->x) * 4, static_cast<size_t>(part->w) * 4);
    save(std::move(pixels), part->w, part->h, static_cast<size_t>(part->w) * 4);
}

bool ScreenshotService::captureTo(uint32_t output_idx, std::string path, std::function<void(bool saved)> done) noexcept {
    if (!comp_) return false;
    auto frame = std::make_shared<Frame>(*comp_, output_idx);
    if (!frame->pixels) return false;
    aside([frame, path = std::move(path), done = std::move(done)] {   // (the desktop stood still for it, a quarter of a second)
        const std::string png = pngOf(frame->pixels, frame->info.width_, frame->info.height_, frame->info.stride_);
        const UniqueFd fd(png.empty() ? -1 : ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
        done(fd && writeAll(fd.get(), png));
    });
    return true;
}

void ScreenshotService::tick(const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool is_secret) {
    if (compositor::focused_surface != focused_) {                     // (what the Assistant may look at)
        focused_ = compositor::focused_surface;
        if (const Window* w = stack_ ? stack_->appWindow(focused_) : nullptr) focus_.note(focused_, w->born_);
    }
    if (recorder_ && comp_ && stack_) recorder_->tick(*comp_, *stack_, drm, cursor_x, cursor_y, drawn, is_secret);
    // A screenshot the GPU has copied by now (take()).
    if (taking_ && comp_) {
        if (const auto got = comp_->takeGrab(VulkanCompositor::kForScreenshot)) {
            taking_ = false;
            const auto* p = got->pixels;
            save(std::make_shared<const std::vector<uint8_t>>(p, p + static_cast<size_t>(got->w) * got->h * 4), got->w, got->h, static_cast<size_t>(got->w) * 4);
            comp_->endGrabs(VulkanCompositor::kForScreenshot);   // (a few MB: not kept between screenshots)
        }
    }
}

// ── The Assistant's look at one window (assistant_look.h) ──────────────────────

bool (*ScreenshotService::isAssistant)(const IpcSocket&) = [](const IpcSocket& c) {
    return !c.isTrusted() && peer::isOneOf(c.fd(), {"assistant"});
};

std::optional<look::Seen> ScreenshotService::seen(uint32_t id, const IpcSocket& asker) const {
    const Window* w = stack_ ? stack_->appWindow(id) : nullptr;
    const auto owner = compositor::g_surface_clients.find(id);
    if (!w || owner == compositor::g_surface_clients.end() || !owner->second) return std::nullopt;
    const IpcSocket& by = *owner->second;
    look::Seen s;
    s.id = id;
    s.born = w->born_;
    s.gen = w->gen_;
    s.app_window = true;
    s.shown = !w->is_minimized_ && !w->tab_hidden_ && w->opacity_ > 0.0f;
    s.system = by.isTrusted();
    s.asker = &by == &asker || isAssistant(by);
    return s;
}

namespace {

void fill(shared::AssistantWindow& r, const Window& w, const std::string& app) {
    const auto put = [](char* to, size_t cap, const std::string& from) {
        size_t n = std::min(from.size(), cap - 1);   // (never half a character)
        while (n > 0 && n < from.size() && (static_cast<unsigned char>(from[n]) & 0xC0) == 0x80) --n;
        std::memcpy(to, from.data(), n);
        to[n] = '\0';
    };
    put(r.app_, sizeof(r.app_), app);
    put(r.title_, sizeof(r.title_), w.title_);
}

// The PNG, sealed: the Assistant can read it, never change it.
UniqueFd sealed(const std::string& png) {
    UniqueFd fd(::memfd_create("assistant-look", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!fd || !writeAll(fd.get(), png) || ::lseek(fd.get(), 0, SEEK_SET) != 0) return {};
    if (::fcntl(fd.get(), F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0) return {};
    return fd;
}

}  // namespace

void ScreenshotService::forAssistant(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) noexcept {
    using shared::AssistantWindow;
    const bool capture = msg.opcode_ == static_cast<uint32_t>(ScreenshotOpcode::ForAssistantCapture);
    AssistantWindow r{};
    if (!isAssistant(*client)) {
        std::cerr << "[XBusDispatcher] DENIED: an app that isn't the Assistant asked to look at a window\n";
        r.result_ = AssistantWindow::Refused;
        return svc::sendReply(client, msg, r);
    }
    if (secret()) { r.result_ = AssistantWindow::Locked; return svc::sendReply(client, msg, r); }
    if (!capture) {
        const auto w = look::choose(focus_, [&](uint32_t id) { return seen(id, *client); });
        if (!w) { r.result_ = AssistantWindow::NoWindow; return svc::sendReply(client, msg, r); }
        const Window* win = stack_->appWindow(w->id);
        r.result_ = AssistantWindow::Ok;
        r.surface_id_ = w->id;
        r.generation_ = w->gen;
        r.width_ = win->frame_w_;
        r.height_ = win->frame_h_;
        const auto owner = compositor::g_surface_clients.find(w->id);
        fill(r, *win, AppSettingsService::appOf(owner->second));
        return svc::sendReply(client, msg, r);
    }
    AssistantWindow asked{};
    std::memcpy(&asked, msg.payload_, sizeof(asked));
    const auto now = seen(asked.surface_id_, *client);
    const look::Still still = look::still(now, asked.generation_);
    if (still != look::Still::Ok) {
        r.result_ = still == look::Still::NotAllowed ? AssistantWindow::Refused : AssistantWindow::Changed;
        return svc::sendReply(client, msg, r);
    }
    const Window* win = stack_->appWindow(asked.surface_id_);
    // Its image and its size, as one commit set them together (never a buffer of a
    // resize beside the old size: a copy past the image's edge can lose the GPU).
    const VkImage image = win->is_subsurface_ ? VK_NULL_HANDLE : win->surface_image_;
    const uint32_t fw = win->frame_w_, fh = win->frame_h_;
    uint32_t largest = 0;
    for (const auto& o : stack_->outputLayout())
        largest = std::max({largest, static_cast<uint32_t>(o.phys_width_), static_cast<uint32_t>(o.phys_height_)});
    if (image == VK_NULL_HANDLE || !comp_ || largest == 0) {
        r.result_ = AssistantWindow::Failed;
        return svc::sendReply(client, msg, r);
    }
    if (!look::sizeOk(fw, fh, largest)) { r.result_ = AssistantWindow::TooBig; return svc::sendReply(client, msg, r); }
    {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        std::lock_guard lk(pace_->first);
        if (!pace_->second.start(now_ms)) { r.result_ = AssistantWindow::Busy; return svc::sendReply(client, msg, r); }
    }
    auto pixels = comp_->readSurface(image, fw, fh);
    if (!pixels) {
        { std::lock_guard lk(pace_->first); pace_->second.done(); }
        r.result_ = AssistantWindow::Failed;
        return svc::sendReply(client, msg, r);
    }
    const auto owner = compositor::g_surface_clients.find(asked.surface_id_);
    const std::string app = AppSettingsService::appOf(owner->second);
    fill(r, *win, app);
    r.surface_id_ = asked.surface_id_;
    r.generation_ = asked.generation_;
    std::cout << "[Screenshot] for the Assistant: " << (app.empty() ? std::string("an app") : app) << " \u201c"
              << look::logged(win->title_) << "\u201d\n";
    // Made smaller and a PNG off the compositor's thread (a large one takes a while).
    aside([client, msg, r, fw, fh, pixels = std::move(*pixels), pace = pace_]() mutable {
        uint32_t w = 0, h = 0;
        const auto small = look::scaledDown(pixels.data(), fw, fh, static_cast<size_t>(fw) * 4, 1568, w, h);
        const std::string png = small.empty() ? std::string() : pngOf(small.data(), w, h, static_cast<size_t>(w) * 4);
        const UniqueFd fd = png.empty() ? UniqueFd{} : sealed(png);
        r.result_ = fd ? shared::AssistantWindow::Ok : shared::AssistantWindow::Failed;
        r.width_ = w;
        r.height_ = h;
        svc::sendReply(client, msg, r, fd ? fd.get() : -1);
        std::lock_guard lk(pace->first);
        pace->second.done();
    });
}

void ScreenshotService::ProcessMessage(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) noexcept {
    CaptureWhat what{};
    std::memcpy(&what, msg.payload_, sizeof(what));
    switch (static_cast<ScreenshotOpcode>(msg.opcode_)) {
        case ScreenshotOpcode::Capture: captureFullScreen(); break;
        case ScreenshotOpcode::Take:    take(what); break;
        case ScreenshotOpcode::Record:
            if (comp_ && stack_ && !secret()) recorder().start(what, *comp_, *stack_);
            break;
        case ScreenshotOpcode::StopRecording: recorder().stop(); break;
        case ScreenshotOpcode::GetStatus: {
            shared::XBusMessage r = msg;
            const auto s = recorder().state();
            std::memset(r.payload_, 0, sizeof(r.payload_));
            std::memcpy(r.payload_, &s, sizeof(s));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
            break;
        }
        default: break;
    }
}

}  // namespace fbx::xserver
