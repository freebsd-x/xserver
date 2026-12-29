#pragma once

// Pictures and videos of the screen (com.freebsdx.Screenshot), for the shell's capture
// bar. On the compositor's thread; a picture is made into a file on one of its own.

#include "shared/protocol.h"
#include "xserver/assistant_look.h"
#include "xserver/ipc_socket.h"
#include "xserver/recorder.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/window_stack.h"

#include <memory>
#include <mutex>

namespace fbx::xserver {

class DrmDevice;

class ScreenshotService {
public:
    static ScreenshotService& getInstance() noexcept;

    void setCompositor(VulkanCompositor* comp, const WindowStack* stack) noexcept { comp_ = comp; stack_ = stack; }

    // The whole first display: saved, copied, and the shell told.
    void captureFullScreen() noexcept;
    // Output `output_idx` to `path` (a PNG) and nothing else (xscreenshot's).
    // False if the screen couldn't be read. Else `done` is told, off the event loop, if
    // the file was saved.
    bool captureTo(uint32_t output_idx, std::string path, std::function<void(bool saved)> done) noexcept;
    // Print Screen: the shell's bar, which starts with a part of the screen.
    void showBar(uint32_t part) noexcept;

    // From the shell; apps get this far only with GetStatus.
    void ProcessMessage(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) noexcept;
    // ForAssistantWhich and ForAssistantCapture, from anyone: only the Assistant is
    // answered (isAssistant); the rest are refused and logged.
    void forAssistant(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) noexcept;
    static bool (*isAssistant)(const IpcSocket& client);
    // After each of the desktop's frames.
    void tick(const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool secret);
    void shutdown() noexcept { recorder_.reset(); }

private:
    void take(const shared::CaptureWhat& what) noexcept;
    Recorder& recorder();

    VulkanCompositor*  comp_{nullptr};
    const WindowStack* stack_{nullptr};
    std::unique_ptr<Recorder> recorder_;
    bool taking_ = false;                               // a screenshot the GPU is copying (take)
    look::Focus focus_;                     // the windows that had the keyboard (assistant_look.h)
    std::shared_ptr<std::pair<std::mutex, look::Pace>> pace_ = std::make_shared<std::pair<std::mutex, look::Pace>>();
    uint32_t    focused_ = 0;
    [[nodiscard]] std::optional<look::Seen> seen(uint32_t id, const IpcSocket& asker) const;
};

}  // namespace fbx::xserver
