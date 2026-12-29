#pragma once

#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <sys/types.h>

#include <memory>
#include <span>
#include <string>
#include <vector>
#include <optional>
#include <functional>

namespace fbx::xserver {
    class IpcSocket;
    class VulkanCompositor;
    class WindowStack;
    class DrmDevice;

    // Did this client register the surface? Defined by the compositor
    // (main.cc), which owns the surface→client map; the Window gate uses it.
    bool clientOwnsSurface(const IpcSocket* client, uint32_t surface_id) noexcept;

    // ShellOpcode::KeyboardGrab — defined by the compositor (main.cc), which
    // owns keyboard focus.
    void shellKeyboardGrab(bool on) noexcept;

    // ShellOpcode::Alive — a trusted client answered (main.cc, which watches the shell: only
    // the shell's answer counts).
    void shellAnswered(const IpcSocket* from, uint32_t serial) noexcept;
    // ShellOpcode::Fullscreen, from that client (main.cc).
    void windowFullscreen(const IpcSocket* from, uint32_t surface_id, bool on) noexcept;
    void windowHoldsPointer(const IpcSocket* from, uint32_t surface_id, bool on) noexcept;
}

namespace fbx::xserver {

// ─── DnD state (shared between xbus_dispatcher and main.cc) ──────────────────

struct DnDDragState {
    bool     active{false};
    uint32_t source_surface{0};
    std::shared_ptr<IpcSocket> source_client;
    char     mime_type[64]{};
    char     data[184]{};
    uint32_t current_target{UINT32_MAX};  // surface currently under cursor
    bool     from_files{false};           // Files is where it started (by its executable)
};

DnDDragState& GetDnDState() noexcept;
void          ClearDnDState() noexcept;

// Send a DnD XBus message to a specific client socket.
void DnDSendToClient(std::shared_ptr<IpcSocket> client,
                     shared::DnDOpcode opcode,
                     float x, float y,
                     const char* mime_type,
                     const char* data = nullptr,
                     int fd = -1) noexcept;

// What a drop of `drag` hands over besides its text: for a file dragged out of Files, that
// one file, opened; otherwise nothing. The drop is the user's choice of the file, as in
// the file picker; any other app could name one it can't read itself.
UniqueFd DnDOpenDropped(const DnDDragState& drag) noexcept;

void RegisterClientForBroadcast(std::shared_ptr<IpcSocket> client);
// The rest of a message the kernel took only part of (IpcSocket::flushUnsent), for each
// client there's room for now.
void FlushUnsentToClients() noexcept;
void InjectInputAction(const shared::InputMessage& input_msg);
void BroadcastXBusMessage(const shared::XBusMessage& msg);
// The processes of the app `id` (by what they run: verifiedAppId) that are connected.
[[nodiscard]] std::vector<pid_t> PidsOfApp(const std::string& id) noexcept;
void SendPresentFeedback(const shared::PresentFeedback& fb);
void BroadcastWorkspaceChanged(uint32_t index) noexcept;
void SendSwitcherAt(uint32_t surface_id);
void SendSwitcherEnd();
void SendDesktopPressed();   // ShellOpcode::DesktopPressed
// All the windows (ShellOpcode::AllWindows): shown or put away, and whether it's up now.
void SendAllWindows(bool open);
bool AllWindowsShown() noexcept;
// The open windows, to the shell, if they changed since it was last told (or `again`).
void RebuildAndBroadcastWindowList(const WindowStack* stack, bool again = false);
void LoadTheme();

struct XBusResult {
    bool consumed;
    std::optional<shared::InputMessage> injected_input;
};

class WindowStack;

class XBusDispatcher {
public:
    using CursorLockCallback    = std::function<void(bool locked)>;
    // (Who asked: only the app under the pointer may set it.)
    using CursorShapeCallback   = std::function<void(const std::shared_ptr<IpcSocket>& client, uint32_t shape)>;
    using RaiseCallback         = std::function<void(uint32_t surface_id)>;
    using WindowCallback        = std::function<void(uint32_t surface_id, bool close)>;   // or minimize
    using RedrawCallback        = std::function<void()>;

    using SessionEndCallback    = std::function<void(bool restart)>;
    static void OnSessionEnd(SessionEndCallback cb)    { session_end_cb_   = std::move(cb); }
    // The desktop ends, or starts again. (From any thread: it only stops the loop.)
    static void endSession(bool restart) { if (session_end_cb_) session_end_cb_(restart); }
    static void OnCursorLock(CursorLockCallback cb)    { cursor_lock_cb_   = std::move(cb); }
    static void OnCursorShape(CursorShapeCallback cb)  { cursor_shape_cb_  = std::move(cb); }
    static void OnRaise(RaiseCallback cb)              { raise_cb_         = std::move(cb); }
    using AskToCloseCallback    = std::function<shared::DesktopCloseReply(bool begin)>;
    // Restarting or switching off is handed to the shell; false: there's none.
    using LeaveCallback         = std::function<bool(const shared::DesktopLeave&)>;
    static void OnLeave(LeaveCallback cb)              { leave_cb_         = std::move(cb); }
    static void OnAskToClose(AskToCloseCallback cb)    { ask_to_close_cb_  = std::move(cb); }
    static void OnWindow(WindowCallback cb)            { window_cb_        = std::move(cb); }
    // The shell asks for a workspace (0 the first), with this window if it isn't 0.
    using WorkspaceCallback = std::function<void(uint32_t workspace, uint32_t surface_id)>;
    static void OnWorkspace(WorkspaceCallback cb)      { workspace_cb_     = std::move(cb); }
    // Fired when a server-side change (e.g. wallpaper) needs the scene recomposited.
    static void OnRedraw(RedrawCallback cb)            { redraw_cb_        = std::move(cb); }

    // Process an incoming message. Returns a result indicating if it was an XBus message and any injected input.
    [[nodiscard]] static XBusResult ProcessMessage(std::shared_ptr<IpcSocket> client, const std::span<const uint8_t>& data, UniqueFd& fd_opt, VulkanCompositor* comp = nullptr, WindowStack* stack = nullptr, bool has_focus = false, DrmDevice* drm = nullptr) noexcept;

private:
    static SessionEndCallback  session_end_cb_;
    static CursorLockCallback  cursor_lock_cb_;
    static CursorShapeCallback cursor_shape_cb_;
    static RaiseCallback       raise_cb_;
    static WindowCallback      window_cb_;
    static WorkspaceCallback   workspace_cb_;
    static AskToCloseCallback  ask_to_close_cb_;
    static LeaveCallback       leave_cb_;
    static RedrawCallback      redraw_cb_;
    static bool openHere(const shared::OpenHere& what, WindowStack* stack);
};

} // namespace fbx::xserver
