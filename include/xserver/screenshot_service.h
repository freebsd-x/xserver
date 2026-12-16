#pragma once

// Pictures and videos of the screen (com.freebsdx.Screenshot), for the shell's capture
// bar. On the compositor's thread; a picture is made into a file on one of its own.

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/recorder.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/window_stack.h"

#include <memory>

namespace fbx::xserver {

class DrmDevice;

class ScreenshotService {
public:
    static ScreenshotService& getInstance() noexcept;

    void setCompositor(VulkanCompositor* comp, const WindowStack* stack) noexcept { comp_ = comp; stack_ = stack; }

    // The whole first display: saved, copied, and the shell told.
    void captureFullScreen() noexcept;
    // Output `output_idx` to `path` (a PNG) and nothing else (fbx-screenshot's).
    bool captureTo(uint32_t output_idx, const char* path) noexcept;
    // Print Screen: the shell's bar, which starts with a part of the screen.
    void showBar(uint32_t part) noexcept;

    // From the shell; apps get this far only with GetStatus.
    void ProcessMessage(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) noexcept;
    // After each of the desktop's frames.
    void tick(const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool secret);
    void shutdown() noexcept { recorder_.reset(); }

private:
    void take(const shared::CaptureWhat& what) noexcept;
    Recorder& recorder();

    VulkanCompositor*  comp_{nullptr};
    const WindowStack* stack_{nullptr};
    std::unique_ptr<Recorder> recorder_;
};

}  // namespace fbx::xserver
