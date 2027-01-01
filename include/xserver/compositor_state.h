#pragma once
#include <functional>
#include "xserver/key_filters.h"

// The compositor's shared state: what main() and the parts of its event loop
// (compositor_loop.h) all read and change. It was file-level statics in
// main.cc; the comments where each is defined (compositor_state.cc) say what
// it is for. Single-threaded (the event loop) unless an atomic.

#include "xserver/buffer_releases.h"
#include "xserver/close_requests.h"
#include "xserver/event_loop.h"
#include "xserver/flip_wait.h"
#include "xserver/ipc_socket.h"
#include "xserver/key_repeat.h"
#include "xserver/window_stack.h"
#include "xserver/xsessiond_device.h"

#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace fbx::xserver {
class DrmDevice;
class VulkanCompositor;
}

namespace fbx::xserver::compositor {

// Windows and the surfaces clients registered.
extern WindowStack window_stack;
extern std::shared_ptr<IpcSocket> active_client;
extern std::shared_ptr<EventLoop> g_loop;
extern std::unordered_map<uint32_t, std::shared_ptr<IpcSocket>> g_surface_clients;
extern std::unordered_map<uint32_t, VkImage> g_surface_images;
struct SurfaceBuffers {
    std::array<VkImage, 2> images{};
    uint32_t generation = 0;
    int shown = -1;   // the one composited from now on (-1: neither yet)
};
extern std::unordered_map<uint32_t, SurfaceBuffers> g_surface_buffers;
extern std::unordered_map<uint32_t, uint32_t> g_fb_cache;
extern std::unordered_set<uint32_t> g_subsurface_ids;
extern std::unordered_set<uint32_t> g_layer_surface_ids;
extern BufferReleases g_releases;
extern CloseRequests g_close_requests;
void sendReleases();
void releaseSurfaceImages(VulkanCompositor* comp, uint32_t id);
inline constexpr uint32_t kMaxSurfaces = 64; // hard cap — prevents Vulkan descriptor pool exhaustion

// How it runs.
extern bool g_headless;
extern bool g_strict_shell_trust;
bool mayRegisterShellSurface(int fd, uint32_t id);
// The desktop's icons (#39) are there, and nothing of the shell's is open over them.
bool shellPopupOpen() noexcept;      // one of the shell's popups (not its taskbar) is open
bool desktopTakesPresses() noexcept;
extern int g_exit_code;
// What it exits with for a GPU that has stopped: startx starts the desktop
// again, rendering in software.
inline constexpr int kSoftwareExitCode = 76;
extern const char* kSocketPath;

// A window was closed or put away: if the keys went to it, they go to the one in front now, or
// with none left to the shell. (They went to the shell always, and what was typed, nowhere.)
void windowLeft(uint32_t id) noexcept;

// Frames and the display.
extern FlipWait g_flips;
extern bool g_dpms_off;
extern bool g_composing_secure;
extern std::atomic<uint64_t> g_secure_frames;
extern std::atomic<bool> g_last_shown_secure;
extern std::atomic<bool> g_redraw_asked;
extern std::atomic<bool> g_assistant_asked;
void noteShown() noexcept;
void drainDrmEvents(DrmDevice* drm, int wait_ms) noexcept;
extern bool g_scene_dirty;
// A Browser window coming in another's place (a tab shown, a new tab, or a new site's
// process carrying on): `swap` is done once it has drawn a frame of `w`x`h` (logical),
// with its page (its title no longer "Loading..."), or after a while if it doesn't;
// till then the old one stays shown. Done at once, the
// window was gone for a moment (nothing drawn yet): a blink. Another for either window
// drops (does) the one waiting.
void swapWhenDrawn(uint32_t new_id, uint32_t old_id, float w, float h, std::function<void()> swap) noexcept;
// Whether one is waiting to be shown in `old_id`'s place.
[[nodiscard]] bool swapWaitingFor(uint32_t old_id) noexcept;
// The same, but for a swap to another window than `but`.
[[nodiscard]] bool swapWaitingForOther(uint32_t old_id, uint32_t but) noexcept;
// Whether a window is held back for the one it carries on from (holdForHandoff).
[[nodiscard]] bool heldForHandoff(uint32_t surface_id) noexcept;
// From each frame: `surface_id` drew one of that logical size.
void noteDrawn(uint32_t surface_id, float w, float h) noexcept;
// A stage of the start was reached (xserver/start_up.h): its first time is what counts.
void startReached(const char* stage) noexcept;
// Reading ahead what the last starts used, from now; and this start's list kept for the next.
void startReadingAhead() noexcept;
// Its title changed (a Browser window's "Loading..." gone: its page is shown).
void noteTitled(uint32_t surface_id) noexcept;
// A window from a Browser started to carry on another's browsing (its arguments say
// so): not shown from its first frame (it would start opening, then be held back when
// the handoff comes: a few frames of it fading in over the old page). The handoff's
// swap shows it; if none comes in kHandoffHoldMs it's shown as any window.
void holdForHandoff(uint32_t surface_id) noexcept;
// It isn't taking another's place after all (no old window): shown now.
void releaseHandoffHold(uint32_t surface_id) noexcept;
inline constexpr int kHandoffHoldMs = 5000;
// The handoff came before the new process had a window: its window, when it comes,
// isn't held (nothing will swap it in). `client`: the new process's connection.
void handoffBeforeWindow(const void* client) noexcept;
[[nodiscard]] bool takeHandoffBeforeWindow(const void* client) noexcept;
// Each tick: the ones waited for too long.
void swapsOverdue() noexcept;
// Close a Browser tab's window and tell its process to end; endsOverdue (each tick) ends
// one that hasn't after a while (its page's script never does).
void endTab(const std::shared_ptr<IpcSocket>& tab) noexcept;
void endsOverdue() noexcept;
// A Browser tab whose page may ask to stay is asked before it's closed (shared::TabClosing):
// true, and it's for it to say. `window`: its whole window is closing. One that doesn't
// answer is closed after two seconds (tabAsksOverdue, each tick).
[[nodiscard]] bool askTab(const std::shared_ptr<IpcSocket>& tab, bool window) noexcept;
void tabAnswered(uint32_t surface_id, shared::TabClosing what, bool window) noexcept;
void tabAsksOverdue() noexcept;
// The program `pid` is to end, from the Task Manager: if a window of its asks before it's
// closed, it comes to the front and is asked. False: none does, or it doesn't answer.
[[nodiscard]] bool askProgram(pid_t pid) noexcept;
// `tab` hung up, its windows still there: if it was the tab shown of several, the next
// has its place (they were left hidden, with no window to reach them by).
void tabGone(const std::shared_ptr<IpcSocket>& tab) noexcept;
// A window's app told whether it can be seen (the Browser draws nothing while it can't).
void tellSeen(uint32_t surface_id, bool seen) noexcept;
// Each tick: those for whom that changed. `anyone`: false with the session switched away
// from, the screen locked or dark.
void tellWhoIsSeen(bool anyone) noexcept;
// The window the person is at is told so, and the one that was that it isn't any more
// (RenderMessageStatus::InFront). `anyone`: somebody can be at one at all.
void tellWhoIsInFront(bool anyone) noexcept;
// The sign-in and lock screens aren't windows: they're told when the display has been dark for two
// seconds, and at once when it's lit again. (Two seconds: the first picture is drawn first, on a
// laptop started with its lid shut too.)
void tellFullScreens(bool dark) noexcept;
extern bool g_show_whole;
extern bool g_seat_active;
extern XsessiondDeviceManager* g_native_vt;

// Input: keyboard repeat, pointer, cursor and focus.
extern KeyRepeat g_key_repeat;
extern float cursor_x;
extern float cursor_y;
extern uint32_t focused_surface;
extern uint32_t g_focus_before_grab;   // the window that had it before the shell; it gets it back when a popup closes
void focusShell() noexcept;
extern uint32_t g_cursor_shape;
extern bool g_cursor_shape_ours;     // set here (an edge, a drag), not by the app under the pointer
extern uint32_t g_cursor_shape_asked;   // by the app under the pointer, since it came there; else the arrow
extern float g_cursor_size_factor;
// Reduce motion (an accessibility setting): windows open, close, move and
// switch without animating.
extern bool g_reduce_motion;
// Sticky, slow and bounce keys (accessibility settings), for the input manager.
extern KeyFilters::Config g_key_filters;
extern bool g_pointer_button_down;
extern uint32_t g_hover_surface;
std::optional<uint32_t> pointerTarget(fbx::xkit::Offset p);
extern uint32_t g_pointer_modifiers;

}  // namespace fbx::xserver::compositor
