#include "xserver/screenshot_service.h"

#include "xserver/clipboard_service.h"
#include "xserver/lock_service.h"
#include "xserver/login_service.h"
#include "xserver/user_services.h"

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

void ScreenshotService::take(const CaptureWhat& what) noexcept {
    if (!comp_ || !stack_ || secret()) return tellTaken({});
    const size_t out = outputOf(what, *stack_);
    auto frame = std::make_shared<Frame>(*comp_, out);
    const auto part = frame->pixels ? partOf(what, *stack_, frame->info.width_, frame->info.height_, stack_->getOutputScale(out)) : std::nullopt;
    if (!part) return tellTaken({});
    std::thread([frame, p = *part] {                       // (a large one takes half a second)
        const std::string png = pngOf(frame->pixels + static_cast<size_t>(p.y) * frame->info.stride_ + static_cast<size_t>(p.x) * 4, p.w, p.h, frame->info.stride_);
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
    }).detach();
}

bool ScreenshotService::captureTo(uint32_t output_idx, const char* path) noexcept {
    if (!comp_) return false;
    const Frame frame(*comp_, output_idx);
    if (!frame.pixels) return false;
    const std::string png = pngOf(frame.pixels, frame.info.width_, frame.info.height_, frame.info.stride_);
    const UniqueFd fd(png.empty() ? -1 : ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
    return fd && writeAll(fd.get(), png);
}

void ScreenshotService::tick(const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool is_secret) {
    if (recorder_ && comp_ && stack_) recorder_->tick(*comp_, *stack_, drm, cursor_x, cursor_y, drawn, is_secret);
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
            (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
            break;
        }
        default: break;
    }
}

}  // namespace fbx::xserver
