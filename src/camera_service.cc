#include "xserver/fs_noexcept.h"
#include "xserver/camera_service.h"
#include "xserver/spawn_util.h"
#include <sys/capsicum.h>
#include <iostream>
#include <algorithm>
#include <climits>
#include "xserver/async_shell.h"
#include "xserver/privacy_service.h"
#include "xserver/shell_util.h"
#include "shared/protocol.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <string>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <signal.h>
// V4L2 headers
#ifdef __linux__
#  include <linux/videodev2.h>
#else
// Minimal V4L2 compatibility stubs for FreeBSD (webcamd exposes /dev/videoN)
#  include <sys/ioccom.h>
#  define V4L2_CAP_VIDEO_CAPTURE  0x00000001
#  define V4L2_BUF_TYPE_VIDEO_CAPTURE 1
struct v4l2_capability {
    uint8_t  driver[16];
    uint8_t  card[32];
    uint8_t  bus_info[32];
    uint32_t version;
    uint32_t capabilities;
    uint32_t device_caps;
    uint32_t reserved[3];
};
struct v4l2_pix_format {
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;
    uint32_t field;
    uint32_t bytesperline;
    uint32_t sizeimage;
    uint32_t colorspace;
    uint32_t priv;
    uint32_t flags;
    uint32_t ycbcr_enc;
    uint32_t quantization;
    uint32_t xfer_func;
};
struct v4l2_format {
    uint32_t type;
    union { struct v4l2_pix_format pix; uint8_t raw_data[200]; } fmt;
};
#  define VIDIOC_QUERYCAP  _IOR('V',  0, struct v4l2_capability)
#  define VIDIOC_G_FMT     _IOWR('V', 4, struct v4l2_format)
#  define VIDIOC_S_FMT     _IOWR('V', 5, struct v4l2_format)
#endif

namespace fbx::xserver {

std::string CameraService::current_device_;
uint32_t    CameraService::current_width_  = 640;
uint32_t    CameraService::current_height_ = 480;
bool        CameraService::recording_      = false;
std::string CameraService::record_path_;
pid_t       CameraService::record_pid_     = -1;
pid_t       CameraService::preview_pid_    = -1;

// A camera gives its pictures to one program at a time. So there is one ffmpeg: for the
// preview, or for a photo, or for a recording that makes the preview's pictures as well.

// Tests have no camera: headless, FBX_TEST_CAMERA stands one in.
static bool g_stand_in = false;
static bool standIn() noexcept { return g_stand_in; }

// "/dev/video0" and no other file or name: the compositor opens it for the app.
static bool isCamera(const std::string& path) noexcept {
    return path.size() == 11 && path.compare(0, 10, "/dev/video") == 0 && path[10] >= '0' && path[10] <= '9';
}

// FreeBSD-X's own (packaging/mkffmpeg.sh) has no GPL parts, and OpenH264 for the video;
// without it, FreeBSD's, with x264.
static constexpr const char* kOwnFfmpeg = "/usr/local/lib/freebsdx/ffmpeg/bin/ffmpeg";
static std::string ffmpeg() { return spawn::firstExecutable({kOwnFfmpeg, "/usr/local/bin/ffmpeg", "/usr/bin/ffmpeg"}); }

static void addEncoder(std::vector<std::string>& a, uint32_t w, uint32_t h) {
    if (ffmpeg() != kOwnFfmpeg) { a.insert(a.end(), {"-c:v", "libx264", "-preset", "ultrafast"}); return; }
    // It's told how many bits a second: 8 for each of a picture's pixels.
    const uint64_t bits = std::clamp<uint64_t>(uint64_t{w} * h * 8, 1'000'000, 20'000'000);
    a.insert(a.end(), {"-c:v", "libopenh264", "-profile:v", "main", "-rc_mode", "quality", "-b:v", std::to_string(bits), "-g", "60"});
}

static std::vector<std::string> from(const std::string& dev, uint32_t w, uint32_t h) {
    std::vector<std::string> a{"-hide_banner", "-nostdin", "-loglevel", "error"};
    if (standIn()) a.insert(a.end(), {"-re", "-f", "lavfi", "-i", "testsrc=size=640x480:rate=15"});
    else a.insert(a.end(), {"-f", "v4l2", "-video_size", std::format("{}x{}", w, h), "-i", dev.empty() ? "/dev/video0" : dev});
    return a;
}

static void addPreview(std::vector<std::string>& a) {
    const uint32_t w = shared::kCameraPreviewWidth, h = shared::kCameraPreviewHeight;
    a.insert(a.end(), {"-map", "0:v", "-vf", std::format("fps=15,scale={0}:{1}:force_original_aspect_ratio=decrease,"
                                                         "pad={0}:{1}:-1:-1,setsar=1", w, h),
                       "-f", "rawvideo", "-pix_fmt", "rgba", "pipe:1"});
}

// Runs ffmpeg with its output into a pipe; `out` is where to read, for the app.
static pid_t startPiped(const std::vector<std::string>& args, UniqueFd& out) noexcept {
    int p[2];
    if (::pipe2(p, O_CLOEXEC) != 0) return -1;
    UniqueFd rd(p[0]), wr(p[1]);
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_READ, CAP_EVENT, CAP_FSTAT);
    if (::cap_rights_limit(rd.get(), &rights) != 0) return -1;
    spawn::Options opt;
    opt.stdout_fd = wr.get();
    const pid_t pid = spawn::start(ffmpeg(), "ffmpeg", args, opt);
    if (pid > 0) out = std::move(rd);
    return pid;
}

void CameraService::stopPreview() noexcept {
    if (preview_pid_ <= 0) return;
    ::kill(preview_pid_, SIGKILL);       // nothing to finish: it writes no file
    ::waitpid(preview_pid_, nullptr, 0);
    preview_pid_ = -1;
}

// The app that recorded has quit: ffmpeg finished the file and ended by itself.
void CameraService::noticeEnd() noexcept {
    if (recording_ && ::waitpid(record_pid_, nullptr, WNOHANG) != 0) {
        recording_ = false;
        record_pid_ = -1;
        record_path_.clear();
    }
}

shared::CameraState CameraService::startPreview(UniqueFd& pictures) noexcept {
    noticeEnd();
    // (A recording has its own; it isn't cut short for a preview.)
    if (PrivacyService::cameraBlocked() || recording_) return getState();
    stopPreview();
    std::vector<std::string> a = from(current_device_, current_width_, current_height_);
    addPreview(a);
    preview_pid_ = startPiped(a, pictures);
    return getState();
}

void CameraService::blocked() noexcept {
    stopPreview();
    if (recording_) stopRecording();     // what there is of it is kept
}

void CameraService::init(bool headless) noexcept {
    g_stand_in = headless && std::getenv("FBX_TEST_CAMERA") != nullptr;
}

std::vector<std::string> CameraService::enumerateDevices() noexcept {
    std::vector<std::string> devs;
    if (standIn()) return {"/dev/video0"};
    for (int i = 0; i < 8; ++i) {
        std::string path = std::format("/dev/video{}", i);
        int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        // Verify it's a V4L2 capture device
        struct v4l2_capability cap{};
        if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
            (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE))
        {
            devs.push_back(path);
        }
        ::close(fd);
    }
    return devs;
}

shared::CameraDevicePage CameraService::listDevices(uint32_t page) noexcept {
    shared::CameraDevicePage pg{};
    auto devs = enumerateDevices();
    pg.total_    = static_cast<uint32_t>(devs.size());
    pg.page_     = page;
    pg.valid_    = 0;
    pg.has_more_ = 0;

    if (page < devs.size()) {
        const std::string& path = devs[page];
        std::strncpy(pg.path_, path.c_str(), sizeof(pg.path_) - 1);

        // Query device name via V4L2
        int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct v4l2_capability cap{};
            if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
                std::strncpy(pg.name_,
                    reinterpret_cast<const char*>(cap.card),
                    sizeof(pg.name_) - 1);
            }
            // Query default frame size
            struct v4l2_format fmt{};
            fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (::ioctl(fd, VIDIOC_G_FMT, &fmt) == 0) {
                pg.width_  = fmt.fmt.pix.width;
                pg.height_ = fmt.fmt.pix.height;
            } else {
                pg.width_ = 640; pg.height_ = 480;
            }
            ::close(fd);
        }
        if (pg.name_[0] == '\0')
            std::strncpy(pg.name_, "Video Capture Device", sizeof(pg.name_) - 1);

        pg.valid_    = 1;
        pg.has_more_ = (page + 1 < devs.size()) ? 1 : 0;
    }
    return pg;
}

std::string CameraService::timestampedPath(const std::string& dir,
                                            const std::string& prefix,
                                            const std::string& ext) noexcept {
    std::time_t t = std::time(nullptr);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", std::localtime(&t));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    // (Two within a second: ffmpeg doesn't write over a file, and the second photo failed.)
    const std::string base = dir + "/" + prefix + "_" + ts;
    std::string out = base + "." + ext;
    for (int n = 2; n < 100 && std::filesystem::exists(out, ec); ++n) out = base + "_" + std::to_string(n) + "." + ext;
    return out;
}

shared::CameraState CameraService::openDevice(const shared::CameraOpenRequest& req) noexcept {
    // Privacy: a global camera block denies access — report the device as not open.
    if (PrivacyService::cameraBlocked()) {
        shared::CameraState st{};
        st.open_ = 0;
        return st;
    }
    const std::string asked = req.path_[0] ? std::string(req.path_, strnlen(req.path_, sizeof(req.path_))) : "/dev/video0";
    if (!isCamera(asked)) return {};
    if (asked != current_device_) { stopPreview(); if (recording_) stopRecording(); }
    current_device_ = asked;
    current_width_  = req.width_  ? req.width_  : 640;
    current_height_ = req.height_ ? req.height_ : 480;

    shared::CameraState st{};
    st.open_   = 1;
    st.width_  = current_width_;
    st.height_ = current_height_;
    std::strncpy(st.path_, current_device_.c_str(), sizeof(st.path_) - 1);
    return st;
}

shared::CameraState CameraService::closeDevice() noexcept {
    stopPreview();
    if (recording_) stopRecording();
    current_device_.clear();
    shared::CameraState st{};
    st.open_ = 0;
    return st;
}

shared::CameraState CameraService::getState() noexcept {
    shared::CameraState st{};
    st.open_      = current_device_.empty() ? 0 : 1;
    st.width_     = current_width_;
    st.height_    = current_height_;
    st.recording_ = recording_ ? 1 : 0;
    std::strncpy(st.path_, current_device_.c_str(), sizeof(st.path_) - 1);
    std::strncpy(st.record_path_, record_path_.c_str(), sizeof(st.record_path_) - 1);
    return st;
}

// Where a capture goes: the app's requested folder only if it resolves inside
// the user's home (the compositor writes it, outside the app's sandbox — any
// other folder would let an app plant files wherever the user can write),
// otherwise ~/<fallback>.
static std::string outputDir(const char* requested, size_t max, const char* fallback) {
    const std::string home = getenv("HOME") ? getenv("HOME") : "/tmp";
    const std::string def = home + "/" + fallback;
    if (!requested[0]) return def;
    std::string req(requested, strnlen(requested, max));
    char real_home[PATH_MAX], real_req[PATH_MAX];
    if (!::realpath(home.c_str(), real_home) || !::realpath(req.c_str(), real_req)) return def;
    const std::string h = real_home, r = real_req;
    if (r == h || r.compare(0, h.size() + 1, h + "/") == 0) return r;
    std::cerr << "[CameraService] ignoring output folder outside the home folder: " << req << "\n";
    return def;
}

shared::CameraStillResult CameraService::captureStill(const shared::CameraStillRequest& req, UniqueFd& photo) noexcept {
    shared::CameraStillResult res{};
    noticeEnd();
    if (PrivacyService::cameraBlocked() || recording_) return res;   // denied, or in use (success_ = 0)
    stopPreview();                       // its user asks for it again afterwards

    std::string dir = outputDir(req.output_dir_, sizeof(req.output_dir_), "Pictures");
    std::string out = timestampedPath(dir, "camera", "jpg");

    // ffmpeg grabs one frame. out derives from client input (the output dir): argv, no
    // shell. Capped so a wedged camera device can't hang the caller.
    std::vector<std::string> a = from(current_device_, current_width_, current_height_);
    a.insert(a.begin(), ffmpeg());
    a.insert(a.end(), {"-frames:v", "1", "-q:v", "2", out});
    int ret = fbx::xserver::spawnArgvRun(a, 20);
    if (ret == 0 && fsn::exists(out)) {
        res.success_ = 1;
        std::strncpy(res.path_, out.c_str(), sizeof(res.path_) - 1);
        photo = UniqueFd(::open(out.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        cap_rights_t rights;
        cap_rights_init(&rights, CAP_READ, CAP_SEEK, CAP_FSTAT);
        if (photo && ::cap_rights_limit(photo.get(), &rights) != 0) photo = UniqueFd();
    }
    return res;
}

shared::CameraState CameraService::startRecording(const shared::CameraRecordRequest& req, UniqueFd& pictures) noexcept {
    if (PrivacyService::cameraBlocked()) return getState();   // denied: no recording
    if (recording_) stopRecording();

    stopPreview();
    std::string dir = outputDir(req.output_dir_, sizeof(req.output_dir_), "Videos");

    record_path_ = timestampedPath(dir, "camera", "mp4");

    // ffmpeg itself, not `sh -c "ffmpeg …"`: record_pid_ must be ffmpeg's, or
    // stopRecording's SIGTERM killed only the shell — ffmpeg was orphaned and
    // kept recording, its MP4 never finalized. (argv: dev and the path are
    // client-derived, only ever arguments.)
    std::vector<std::string> a = from(current_device_, current_width_, current_height_);
    a.insert(a.end(), {"-map", "0:v"});
    addEncoder(a, current_width_, current_height_);
    a.insert(a.end(), {"-pix_fmt", "yuv420p", record_path_});
    addPreview(a);
    const pid_t pid = startPiped(a, pictures);
    if (pid < 0) return getState();
    record_pid_ = pid;
    recording_  = true;

    return getState();
}

shared::CameraRecordResult CameraService::stopRecording() noexcept {
    shared::CameraRecordResult res{};
    if (!recording_) return res;

    if (record_pid_ > 0) {
        ::kill(record_pid_, SIGTERM);
        // It finishes the file, for which the app has to go on reading the pictures. If
        // it doesn't, ffmpeg can't get there: it's ended after a while.
        int status = 0;
        for (int i = 0; ::waitpid(record_pid_, &status, WNOHANG) == 0; ++i) {
            if (i == 100) { ::kill(record_pid_, SIGKILL); ::waitpid(record_pid_, &status, 0); break; }
            ::usleep(50'000);
        }
        record_pid_ = -1;
    }
    recording_ = false;

    if (fsn::exists(record_path_)) {
        res.success_ = 1;
        std::strncpy(res.path_, record_path_.c_str(), sizeof(res.path_) - 1);
    }
    record_path_.clear();
    return res;
}

} // namespace fbx::xserver
