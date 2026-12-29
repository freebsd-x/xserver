#pragma once
#include <utility>
#include <functional>
#include "xserver/ipc_socket.h"
#include "xserver/remote_input.h"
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

struct ssl_ctx_st;

namespace fbx::xserver {

class VulkanCompositor; // forward

class RemoteDesktopService {
public:
    static void setCompositor(VulkanCompositor* comp) noexcept;
    // At the desktop's start: the password as it was left, and on again if it was on (so a
    // computer that restarts can be reached again, at its sign-in screen).
    static void restore() noexcept;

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
    // Each turn of the desktop's loop. `drew`: the screen was drawn again in this one.
    static void tick(bool drew) noexcept;
    // Where the pointer is, asked in drainInjectedInput().
    static void setPointerQuery(std::function<std::pair<float, float>()> query) noexcept;
    // The pointer's shape now and how large it's drawn, asked in tick(): a viewer that
    // draws the pointer itself is sent it.
    static void setCursorQuery(std::function<std::pair<uint32_t, float>()> query) noexcept;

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
        RemoteInput          input;           // what it holds down
        bool                 zrle = false;
        rfb::Zrle            packer;
        std::vector<uint8_t> last;            // the picture sent last, a row right after another
        bool                 wanted = false;  // it asked for a picture and hasn't had it
        bool                 whole = true;    // ... all of it, not only what changed
        bool                 cursor = false;  // it draws the pointer itself, in the shape it's sent
        uint64_t             cursor_sent = ~uint64_t{0};   // the shape and size it has
        std::vector<uint32_t> cursor_picture;   // ... as they look (several shapes are drawn as the arrow), and where it points
        uint32_t             w = 0, h = 0;    // the screen's size, as it was told
        uint64_t             drawn_seen = ~uint64_t{0};   // drawn_ when its last picture was asked for
        bool                 resizes = false; // it can be told another (DesktopSize)
        bool                 clip_extended = false;   // it knows the Extended Clipboard (UTF-8)
        uint64_t             clip_seen = 0;   // ClipboardService::changes() when it was last told
        std::string          clip_own;        // what it copied itself: not sent back to it
    };
    static bool sendFrameUpdate(int fd, Visitor& v) noexcept;
    static ssl_ctx_st* tlsContext() noexcept;
    static shared::RemoteDesktopStatus status() noexcept;

    // The screen's picture. Only the event loop may take one (the GPU's queue is its own); a
    // visitor's thread asks, and tick() takes it.
    struct Picture {
        UniqueFd fd;
        shared::ScreencopyFrameInfo info{};
    };
    static std::shared_ptr<Picture> askPicture() noexcept;   // null: there was none in time
    // What a visitor typed and pointed at, for the desktop's next turn.
    static void take(const std::vector<RemoteInput::Event>& events) noexcept;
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
    static std::deque<RemoteInput::Event>   inject_queue_;
    static std::function<std::pair<float, float>()> pointer_query_;

    static std::function<std::pair<uint32_t, float>()> cursor_query_;   // the desktop's thread only
    static std::atomic<uint64_t>    drawn_;                  // how many times the screen has been drawn
    static std::atomic<uint64_t>    cursor_now_;             // the shape, and its size in thousandths above it
    static std::mutex               picture_mutex_;          // for these four
    static std::condition_variable  picture_taken_;
    static uint64_t                 pictures_asked_, pictures_taken_;
    static std::shared_ptr<Picture> picture_;
};

} // namespace fbx::xserver
