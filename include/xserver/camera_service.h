#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <string>
#include <vector>
#include <sys/types.h>

namespace fbx::xserver {

// Each of these may wait for a camera or for ffmpeg: they run on one worker thread (see
// the dispatcher), in order, never on the event loop.
class CameraService {
public:
    // Headless, FBX_TEST_CAMERA in the environment stands a camera in.
    static void init(bool headless) noexcept;

    // Returns one page of detected V4L2 devices
    static shared::CameraDevicePage listDevices(uint32_t page) noexcept;

    // Capture one frame from the active device to ~/Pictures/camera_TIMESTAMP.jpg
    // Returns the saved path on success, empty on failure.
    // `photo`: the file it saved, open to read.
    static shared::CameraStillResult captureStill(const shared::CameraStillRequest& req, UniqueFd& photo) noexcept;

    // Live pictures, as they come: raw frames read from `pictures` (see CameraOpcode::Preview).
    static shared::CameraState startPreview(UniqueFd& pictures) noexcept;

    // The camera was switched off in Privacy: whatever uses it ends.
    static void blocked() noexcept;

    // Start recording from the active device to ~/Videos/camera_TIMESTAMP.mp4
    // `pictures`: the preview, as startPreview's.
    static shared::CameraState startRecording(const shared::CameraRecordRequest& req, UniqueFd& pictures) noexcept;

    // Stop ongoing recording; returns the saved path.
    static shared::CameraRecordResult stopRecording() noexcept;

    // Open / close (tracks current device for capture operations)
    static shared::CameraState openDevice(const shared::CameraOpenRequest& req) noexcept;
    static shared::CameraState closeDevice() noexcept;

    static shared::CameraState getState() noexcept;

private:
    static std::string    current_device_;
    static uint32_t       current_width_;
    static uint32_t       current_height_;
    static bool           recording_;
    static std::string    record_path_;
    static pid_t          record_pid_;
    static pid_t          preview_pid_;
    static void           stopPreview() noexcept;
    static void           noticeEnd() noexcept;

    static std::string timestampedPath(const std::string& dir,
                                       const std::string& prefix,
                                       const std::string& ext) noexcept;
    static std::vector<std::string> enumerateDevices() noexcept;
};

} // namespace fbx::xserver
