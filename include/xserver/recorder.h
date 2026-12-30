#pragma once
// Records the screen, a window or an area: copies what's drawn as it's drawn, and has
// xrecord (a process of its own) make the video. All on the compositor's thread, but for
// the sounds and xrecord's start (a spawn waits for the new program, up to 0.2 s on a busy
// machine: the desktop stood still each time a recording began).

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/record_wire.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/window_stack.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <sys/types.h>
#include <thread>

namespace fbx::xserver {

class DrmDevice;

// The pixels of an output that are asked for; none if there's nothing of it there.
[[nodiscard]] std::optional<VulkanCompositor::Part> partOf(const shared::CaptureWhat& what, const WindowStack& stack, uint32_t width, uint32_t height, float scale);
// The output that's on.
[[nodiscard]] size_t outputOf(const shared::CaptureWhat& what, const WindowStack& stack) noexcept;

// A picture with clear parts (premultiplied ARGB) over others (w * 4 bytes a row), its
// corner at x, y of them, which may be outside.
void drawOver(uint8_t* to, uint32_t w, uint32_t h, const uint32_t* from, uint32_t stride, uint32_t size, int32_t x, int32_t y) noexcept;

// A new file for a capture, never one that's there: its name is in `path`.
[[nodiscard]] UniqueFd newCapture(const char* folder, const char* name, const char* end, std::string& path);

class Recorder {
public:
    using State = shared::ScreenshotRecordingState;
    // `tell`: each time the state changes.
    explicit Recorder(std::function<void(const State&)> tell) : tell_(std::move(tell)) {}
    ~Recorder();

    void start(const shared::CaptureWhat& what, VulkanCompositor& comp, const WindowStack& stack);
    void stop() noexcept { end({}); }
    [[nodiscard]] bool on() const noexcept { return state_ == State::Recording; }
    [[nodiscard]] State state() const;

    // After each frame of the desktop's, drawn or not. `secret`: the screen is locked.
    void tick(VulkanCompositor& comp, const WindowStack& stack, const DrmDevice* drm, float cursor_x, float cursor_y, bool drawn, bool secret);

private:
    void end(const std::string& why);           // makes the video whole; `why` if the user didn't ask
    void over(bool made);                       // xrecord is done
    void read();
    void refuse(const std::string& why);
    bool send(const record::Message& m, size_t size) noexcept;
    void hear(std::span<const int16_t> pcm) noexcept;

    std::function<void(const State&)> tell_;
    uint32_t state_ = State::None;
    shared::CaptureWhat what_{};
    record::Plan plan_{};
    std::string path_, why_;
    std::atomic<pid_t> pid_{-1};                // xrecord's, once it's started
    std::thread starting_;                      // starts it; joined before pid_ is wanted
    std::mutex socket_mutex_;                   // the sounds come on their own thread
    UniqueFd socket_;
    uint8_t* slots_ = nullptr;
    bool free_[record::kSlots]{};
    bool first_ = true;                         // nothing copied yet: whether or not it's drawn anew
    bool wanted_ = false;                       // something was drawn since the last copy
    int64_t grabbed_us_ = 0, due_us_ = 0, looked_us_ = 0, ended_us_ = 0;
    float pointer_x_ = -1, pointer_y_ = -1;     // where it was at the last copy,
    int32_t pointer_at_x_ = 0, pointer_at_y_ = 0;   // and in that copy's pixels
};

}  // namespace fbx::xserver
