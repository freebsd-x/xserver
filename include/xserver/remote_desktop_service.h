#pragma once
#include "xserver/ipc_socket.h"
#include "xserver/rfb_encode.h"
#include "xserver/unique_fd.h"
#include "shared/protocol.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fbx::xserver {

class VulkanCompositor; // forward

class RemoteDesktopService {
public:
    static void setCompositor(VulkanCompositor* comp) noexcept;

    // XBus message handler
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Called from the render timer in main.cc to inject remote input
    static std::vector<shared::InputMessage> drainInjectedInput() noexcept;

    // Queue a synthetic input event for the compositor to process next frame.
    // Used by the VNC server and by the headless test harness (Headless/InjectInput).
    static void pushInjectedInput(const shared::InputMessage& msg) noexcept;

    static bool isRunning() noexcept;

    // At each frame, on the event loop: the picture visitors wait for, if any does.
    static void tick() noexcept;

private:
    static void startServer() noexcept;
    static void stopServer() noexcept;
    static void acceptLoop() noexcept;
    static void clientLoop(int client_fd) noexcept;
    static bool doVncAuth(int fd, const std::string& password) noexcept;
    static std::string currentPassword() noexcept;
    // A visitor: how it wants its pixels, whether it unpacks ZRLE, and the picture it has.
    struct Visitor {
        rfb::PixelFormat     format;
        bool                 zrle = false;
        rfb::Zrle            packer;
        std::vector<uint8_t> last;            // the picture sent last, a row right after another
        bool                 wanted = false;  // it asked for a picture and hasn't had it
        bool                 whole = true;    // ... all of it, not only what changed
    };
    static bool sendFrameUpdate(int fd, uint32_t w, uint32_t h, Visitor& v) noexcept;

    // The screen's picture. Only the event loop may take one (the GPU's queue is its own); a
    // visitor's thread asks, and tick() takes it.
    struct Picture {
        UniqueFd fd;
        shared::ScreencopyFrameInfo info{};
    };
    static std::shared_ptr<Picture> askPicture() noexcept;   // null: there was none in time
    static void injectKeyEvent(uint32_t keysym, uint8_t down) noexcept;
    static void injectPointerEvent(uint8_t btn, uint16_t x, uint16_t y) noexcept;
    static void broadcastStatus() noexcept;

    static VulkanCompositor*         comp_;
    static std::atomic<bool>         running_;
    static std::atomic<uint32_t>     client_count_;
    static int                       listen_fd_;
    static std::thread               accept_thread_;
    static std::string               password_;   // guarded by password_mutex_
    static std::mutex                password_mutex_;
    static constexpr uint16_t        kPort = 5900;

    static std::mutex                       inject_mutex_;
    static std::deque<shared::InputMessage> inject_queue_;

    static std::mutex               picture_mutex_;          // for these four
    static std::condition_variable  picture_taken_;
    static uint64_t                 pictures_asked_, pictures_taken_;
    static std::shared_ptr<Picture> picture_;
};

} // namespace fbx::xserver
