// The compositor's shared state (compositor_state.h). Was file-level statics
// in main.cc (review #8).

#include "xserver/compositor_state.h"
#include "shared/event_log.h"
#include "shared/app_data.h"
#include "xserver/start_up.h"
#include "xserver/aside.h"
#include "xserver/login_service.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <chrono>
#include "xserver/window_cover.h"
#include <csignal>
#include <poll.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <cstdio>
#include "xserver/fs_noexcept.h"
#include "xserver/key_repeat.h"
#include "xserver/fetch_broker.h"
#include "xserver/compositor_loop.h"
#include "xserver/buffer_releases.h"
#include "xserver/crash_handler.h"
#include "xserver/drm_device.h"
#include "xserver/event_loop.h"
#include "xserver/seat_manager.h"
#include "xserver/xsessiond_device.h"
#include "xserver/input_manager.h"
#include <spawn.h>
#include "xserver/shortcuts.h"
#include "xserver/shell_input_region.h"
#include "xserver/peer_identity.h"
#include "xserver/spawn_util.h"
#include "xserver/accessibility_service.h"
#include "xserver/scrolldir_service.h"
#include "xserver/touchpad_service.h"
#include "xserver/pointer_service.h"
#include "xserver/refresh_rate_service.h"
#include "xserver/color_filter_service.h"
#include "xserver/nightlight_service.h"
#include <array>
#include "xserver/micmute_service.h"
#include "xserver/wakelock_service.h"
#include "xserver/gps_service.h"
#include "xserver/window_stack.h"
#include "xserver/window_decorator.h"
#include "xserver/vulkan_compositor.h"
#include "shared/gpu_order.h"
#include "xserver/ipc_socket.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/audio_service.h"
#include "xserver/sleep_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/screenshot_service.h"
#include "xserver/user_services.h"
#include "xserver/device_services.h"
#include "xserver/personal_services.h"
#include "xserver/desktop_services.h"
#include "xserver/keyboard_shortcuts_service.h"
#include "xserver/keymap_service.h"
#include "xserver/color_profile_service.h"
#include "xserver/opt_storage_service.h"
#include "xserver/notif_services.h"
#include "xserver/lock_service.h"
#include "xserver/idle_service.h"
#include "xserver/terminal_service.h"
#include "xserver/login_service.h"
#include "xserver/session_service.h"
#include "xserver/udev_monitor.h"
#include "xserver/display_service.h"
#include "xserver/ime_service.h"
#include "xserver/mime_service.h"
#include "xserver/app_manager_service.h"
#include <filesystem>
#include <libudev.h>
#include "xserver/config_service.h"
#include "xserver/motion_engine.h"
#include "xserver/system_service.h"
#include "xserver/notification_service.h"
#include "xserver/power_service.h"
#include "xserver/backlight_service.h"
#include "xserver/power_profile_service.h"
#include "xserver/seat_service.h"
#include "xserver/camera_service.h"
#include "xserver/tray_service.h"
#include "xserver/clipboard_history_service.h"
#include "xserver/security_events_service.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/locale_service.h"
#include "xserver/keychain_service.h"
#include "xserver/media_player_service.h"
#include "xserver/weather_service.h"
#include "xserver/disk_service.h"
#include "xserver/font_manager_service.h"
#include "xserver/gamepad_manager.h"
#include "xserver/remote_desktop_service.h"
#include "xserver/virtual_keyboard_service.h"
#include "xserver/headless_service.h"
#include "xserver/shm_frame.h"
#include "shared/protocol.h"
#include "shared/logger.h"
#include <iostream>
#include <stdexcept>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/kbio.h>
#include <vector>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <drm_fourcc.h>
#include "xwayland-bridge/wayland_bridge.h"

extern "C" char** environ;  // POSIX doesn't guarantee a header declares it
namespace shared = fbx::shared; // allows shared::XYZ qualified access
using namespace fbx::shared;    // allows unqualified Logger, RenderMessage, etc.
using namespace fbx::xserver;
using namespace fbx::xwayland;
using namespace fbx;
namespace fbx::xserver { bool SendToShell(const shared::XBusMessage&); }   // xbus_dispatcher.cc

namespace fbx::xserver::compositor {

WindowStack window_stack;
std::shared_ptr<IpcSocket> active_client = nullptr;
std::shared_ptr<EventLoop> g_loop = nullptr;
std::unordered_map<uint32_t, std::shared_ptr<IpcSocket>> g_surface_clients;
std::unordered_map<uint32_t, VkImage> g_surface_images;
// Double-buffered dmabuf imports: one imported VkImage per client render buffer
// (index 0/1), so the compositor composites the buffer the client just finished
// while the client draws into the other — no tearing from reading a buffer
// mid-rewrite. These are the OWNING handles for dmabuf surfaces (released on
// disconnect/close); g_surface_images stays the owner for solid-color surfaces.
// `generation`: which pair of the client's they are (a resized window's are new ones).
std::unordered_map<uint32_t, SurfaceBuffers> g_surface_buffers;
std::unordered_map<uint32_t, uint32_t> g_fb_cache;
std::unordered_set<uint32_t> g_subsurface_ids;   // surfaces created via wl_subcompositor
std::unordered_set<uint32_t> g_layer_surface_ids; // surfaces created via zwlr_layer_shell

// Release every GPU image owned for a surface and drop its bookkeeping. A dmabuf
// surface owns its images through g_surface_buffers (one per double-buffer index);
// g_surface_images then holds only a NON-owning alias to the active one, so we
// release from g_surface_buffers and must not double-free that alias. A
// solid-color surface instead owns its single image directly in g_surface_images.
// Buffers the compositor is done with, for clients that wait for them (BufferReleased).
BufferReleases g_releases;
CloseRequests g_close_requests;
void sendReleases() {
    for (const auto& rel : g_releases.take()) {
        const auto it = g_surface_clients.find(rel.surface);
        if (it == g_surface_clients.end() || !it->second) continue;
        RenderMessage m{};
        m.surface_id_ = rel.surface;
        m.status_ = RenderMessageStatus::BufferReleased;
        m.buffer_index_ = rel.index;
        (void)it->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
    }
}

void releaseSurfaceImages(VulkanCompositor* comp, uint32_t id) {
    g_releases.drop(id);   // its buffers are gone: nothing to release
    auto bit = g_surface_buffers.find(id);
    if (bit != g_surface_buffers.end()) {
        for (VkImage img : bit->second.images) if (img != VK_NULL_HANDLE) comp->releaseImage(img);
        g_surface_buffers.erase(bit);
        g_surface_images.erase(id);   // alias into the buffers just freed — not owned
        return;
    }
    auto iit = g_surface_images.find(id);
    if (iit != g_surface_images.end()) {
        comp->releaseImage(iit->second);   // solid-color owner
        g_surface_images.erase(iit);
    }
}


// --headless (a test harness: no seat, no spawned shell). --strict-shell-trust
// keeps the live seat's shell-surface check on in headless (to test it).
bool g_headless = false;
bool g_strict_shell_trust = false;

// May this client register a shell surface (the desktop shell, lock screen or
// greeter)? A shell surface is trusted: it may call the shell-only services,
// which reach the root broker (firewall, rc services, /etc/hosts…). Before,
// any client could send ShellSurfaceCreated and be trusted. Now its process
// must be running one of the shell binaries (kern.proc.pathname of the peer's
// pid, LOCAL_PEERCRED) — a sandboxed app can't exec one. Headless allows any
// client: whoever runs a headless compositor can already reach the broker.

bool mayRegisterShellSurface(int fd, uint32_t id) {
    if (g_headless && !g_strict_shell_trust) return true;
    // The desktop's icons are Files' (and only that id is: it isn't trusted).
    if (id == shared::kDesktopSurfaceId) return peer::isOneOf(fd, {"files"});
    if (LoginService::askingWho() && peer::isOneOf(fd, {"installer"})) return true;   // (the first-start page, for the sign-in screen)
    return peer::isOneOf(fd, {"xshell", "lockscreen", "xlogin"});
}
bool shellPopupOpen() noexcept {
    const auto& outs = window_stack.outputLayout();
    return shellregion::any(outs.empty() ? 1e9f : outs[0].height_ - kDockHeight);
}
bool desktopTakesPresses() noexcept {
    return g_surface_clients.contains(shared::kDesktopSurfaceId) && !shellPopupOpen();
}
FlipWait g_flips; // single-threaded event loop — no race
// The displays are powered down (DPMS off) for the idle dark phase: set once its black
// frame has flipped, cleared (powered up) before anything's drawn again.
bool g_dpms_off = false;
// Keyboard repeat (a held key types again and again): libinput doesn't make it.
KeyRepeat g_key_repeat;
// Frames shown locked or dark (nothing of the desktop in them): SleepService
// waits for one before it suspends, so waking never shows the desktop.
bool g_composing_secure = false;            // the frame being composed is
std::atomic<uint64_t> g_secure_frames{0};
std::atomic<bool> g_last_shown_secure{false};
std::atomic<bool> g_redraw_asked{false};    // from another thread
std::atomic<bool> g_assistant_asked{false}; // a headset's button: the Assistant, listening
void noteShown() noexcept {
    g_last_shown_secure = g_composing_secure;
    if (g_composing_secure) ++g_secure_frames;
}

// What the compositor exits with: 0, or kSessionRestartExitCode for xsession restart.
int g_exit_code = 0;


// (A page flip's completion event clears its flag in g_flips. If one is ever dropped, e.g.
// by a mode set during the greeter→shell handoff, renderTick would wait for it forever, the
// display wedged on its last frame: it gives up on one that takes well over a frame.)

// Read any DRM events (page-flip completions) already waiting on the device,
// without blocking past wait_ms. The flip watchdog calls it before deciding a
// flip was lost: after the event loop was busy (a slow handler) the completion
// is usually just sitting unread. Declaring that flip lost and issuing another
// let the late completion clear the flag for the NEW flip, so the frame
// after it was committed too early and failed with -EBUSY.
void drainDrmEvents(DrmDevice* drm, int wait_ms) noexcept {
    if (!drm) return;
    struct pollfd pfd{drm->fd(), POLLIN, 0};
    while (poll(&pfd, 1, wait_ms) > 0 && (pfd.revents & POLLIN)) {
        drm->handleEvent();
        wait_ms = 0;
    }
}
// Set whenever something that affects the screen changes (a client frame, input,
// a window add/remove). The render timer composites+flips only when this is set
// (or an animation is in flight), so a *static* scene stops page-flipping and
// holds a steady frame — continuously re-flipping identical buffers made the
// whole screen blink on the login greeter. A periodic safety redraw bounds the
// cost of any missed signal so the display can never wedge.
bool g_scene_dirty = true;

namespace {
struct WaitingSwap {
    uint32_t new_id, old_id;
    float w, h;
    std::chrono::steady_clock::time_point by;
    std::function<void()> swap;
};
std::vector<WaitingSwap> g_waiting_swaps;
std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> g_handoff_holds;   // shown by then
std::unordered_map<uint32_t, std::pair<float, float>> g_drawn_size;   // each window's last frame's
bool fits(float a, float b) { return std::fabs(a - b) <= 2.0f; }
// Its page shown, not still coming (the Browser's "Loading..." till then): as Chrome
// holds the old page's paint, the old window stays till the new one has something.
bool showsPage(uint32_t id) {
    const std::string title = window_stack.windowTitle(id);
    return !title.empty() && title != "Loading...";
}
bool ready(const WaitingSwap& s) {
    const auto drawn = g_drawn_size.find(s.new_id);
    return drawn != g_drawn_size.end() && fits(drawn->second.first, s.w) && fits(drawn->second.second, s.h) && showsPage(s.new_id);
}
void doSwaps(const std::function<bool(const WaitingSwap&)>& which) {
    std::vector<std::function<void()>> due;
    std::erase_if(g_waiting_swaps, [&](WaitingSwap& s) {
        if (!which(s)) return false;
        due.push_back(std::move(s.swap));
        return true;
    });
    for (auto& f : due) if (f) f();
}
}   // namespace

std::vector<std::pair<const void*, std::chrono::steady_clock::time_point>> g_handoff_before_window;

void handoffBeforeWindow(const void* client) noexcept {
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(g_handoff_before_window, [&](const auto& e) { return now - e.second > std::chrono::seconds(30); });
    g_handoff_before_window.emplace_back(client, now);
}

bool takeHandoffBeforeWindow(const void* client) noexcept {
    const auto it = std::find_if(g_handoff_before_window.begin(), g_handoff_before_window.end(),
                                 [&](const auto& e) { return e.first == client; });
    if (it == g_handoff_before_window.end()) return false;
    g_handoff_before_window.erase(it);
    return true;
}

void holdForHandoff(uint32_t surface_id) noexcept {
    std::fprintf(stderr, "[swap] window %u held: it carries on another window's browsing\n", surface_id);
    window_stack.holdBack(surface_id);
    g_handoff_holds[surface_id] = std::chrono::steady_clock::now() + std::chrono::milliseconds(kHandoffHoldMs);
}

void releaseHandoffHold(uint32_t surface_id) noexcept {
    if (g_handoff_holds.erase(surface_id)) {
        window_stack.releaseHold(surface_id);
        g_scene_dirty = true;
    }
}

void swapWhenDrawn(uint32_t new_id, uint32_t old_id, float w, float h, std::function<void()> swap) noexcept {
    g_handoff_holds.erase(new_id);   // (the swap shows it now, or its own wait running out)
    doSwaps([&](const WaitingSwap& s) { return s.new_id == new_id || s.new_id == old_id || s.old_id == new_id; });
    WaitingSwap s{new_id, old_id, w, h, std::chrono::steady_clock::now() + std::chrono::milliseconds(1500), std::move(swap)};
    if (ready(s)) {
        if (s.swap) s.swap();
        return;
    }
    g_waiting_swaps.push_back(std::move(s));
}

bool swapWaitingFor(uint32_t old_id) noexcept {
    return std::ranges::any_of(g_waiting_swaps, [&](const WaitingSwap& s) { return s.old_id == old_id; });
}

bool swapWaitingForOther(uint32_t old_id, uint32_t but) noexcept {
    return std::ranges::any_of(g_waiting_swaps, [&](const WaitingSwap& s) { return s.old_id == old_id && s.new_id != but; });
}

bool heldForHandoff(uint32_t surface_id) noexcept { return g_handoff_holds.contains(surface_id); }

// When the desktop's process began: the taskbar's first frame is timed from it.
static const auto g_process_start = std::chrono::steady_clock::now();

static startup::Stages g_stages;
static const time_t g_process_start_clock = ::time(nullptr);

void startReached(const char* stage) noexcept {
    try {
        g_stages.reached(stage, static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - g_process_start).count()));
    } catch (...) {}
}

static std::string startList() { return fbx::shared::appdata::cacheRoot() + "/start-files"; }
static std::atomic<bool> g_no_more_ahead{false};

// This start's files are looked for twice: with the sign-in screen up (it's gone later), and
// a while after the taskbar, when the apps opened first are there too.
static void keepStartList(long after_ms) noexcept {
    if (const char* ms = std::getenv("FBX_TEST_START_LIST_MS")) after_ms = std::atol(ms);
    aside([after_ms, of = ::getpid()] {
        static std::mutex one;
        static std::vector<std::string> seen;
        std::this_thread::sleep_for(std::chrono::milliseconds(after_ms));
        std::lock_guard lk(one);
        const std::string path = startList();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        const std::size_t n = startup::record(path, of, seen);
        fbx::event::info("Start-up: " + std::to_string(n) + " programs, libraries and fonts listed for reading ahead next time");
    });
}

void startReadingAhead() noexcept {
    aside([] {
        try {
            const auto list = startup::parseList(startup::slurp(startList()));
            if (list.empty()) return;
            const auto from = std::chrono::steady_clock::now();
            const startup::Read r = startup::readAhead(list, g_no_more_ahead);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
            fbx::event::info("Start-up: read ahead " + std::to_string(r.files) + " files, " + std::to_string(r.bytes >> 20)
                             + " MB, in " + startup::seconds(static_cast<long>(ms)));
        } catch (...) {}
    });
}

// Once after each boot: what the system started before the desktop, and when.
static void tellBoot() noexcept {
    try {
        const time_t kernel = startup::kernelStart();
        if (kernel <= 0 || g_process_start_clock < kernel) return;
        const std::string mark = fbx::shared::appdata::cacheRoot() + "/boot-told", boot = std::to_string(kernel);
        if (startup::slurp(mark) == boot) return;
        fbx::event::info("Start-up: " + startup::earlierLine(static_cast<long>(g_process_start_clock - kernel),
                                                             startup::startedBefore(kernel, g_process_start_clock)));
        std::ofstream(mark, std::ios::trunc) << boot;
    } catch (...) {}
}

void noteDrawn(uint32_t surface_id, float w, float h) noexcept {
    if (surface_id != shared::kShellSurfaceId && LoginService::isGreeterActive() && !g_stages.has("sign-in screen")) {
        startReached("sign-in screen");
        keepStartList(3000);
    }
    // The taskbar's first frame, once: how long a start takes to a usable desktop (the
    // roadmap's "under 1 s", which the startup-time e2e holds it to).
    static bool taskbar_told = false;
    if (surface_id == shared::kShellSurfaceId && !taskbar_told) {
        taskbar_told = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - g_process_start).count();
        fbx::event::info("Taskbar drawn " + std::to_string(ms) + " ms after the desktop started");
        startReached("taskbar");
        fbx::event::info("Start-up: " + g_stages.line());
        tellBoot();
        keepStartList(20000);
    }
    g_drawn_size[surface_id] = {w, h};
    if (g_drawn_size.size() > 4096) g_drawn_size.clear();   // (ids gone; each is told again)
    doSwaps([&](const WaitingSwap& s) { return s.new_id == surface_id && ready(s); });
}

void noteTitled(uint32_t surface_id) noexcept {
    if (!g_waiting_swaps.empty()) doSwaps([&](const WaitingSwap& s) { return s.new_id == surface_id && ready(s); });
}

void swapsOverdue() noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (!g_handoff_holds.empty()) {
        std::vector<uint32_t> due;
        for (const auto& [id, by] : g_handoff_holds) if (now >= by) due.push_back(id);
        for (uint32_t id : due) {
            std::fprintf(stderr, "[swap] window %u held for a handoff that didn't come: shown\n", id);
            releaseHandoffHold(id);
        }
    }
    if (g_waiting_swaps.empty()) return;
    // (Said: a new page's window shown before it was ready is a dark or blank moment;
    // this tells which wait ran out, and what it hadn't got.)
    for (const WaitingSwap& w : g_waiting_swaps) {
        if (now < w.by) continue;
        const auto d = g_drawn_size.find(w.new_id);
        std::fprintf(stderr, "[swap] window %u shown in %u's place unready after 1.5 s: %s\n", w.new_id, w.old_id,
                     d == g_drawn_size.end() ? "nothing drawn yet" : ready(w) ? "ready" : "drawn, not at its size or not titled");
    }
    doSwaps([&](const WaitingSwap& s) { return now >= s.by || !g_surface_clients.contains(s.new_id); });
}
namespace {
struct EndingTab {
    std::weak_ptr<IpcSocket> socket;
    std::chrono::steady_clock::time_point by;
};
std::vector<EndingTab> g_ending_tabs;
}   // namespace

void windowLeft(uint32_t id) noexcept {
    if (id == 999u || (focused_surface != id && g_focus_before_grab != id)) return;
    const auto open = window_stack.openWindows();
    const auto next = std::ranges::find_if(open, [id](const Window* w) { return !w->is_minimized_ && w->surface_id_ != id; });
    const uint32_t to = next == open.end() ? 0 : (*next)->surface_id_;
    if (g_focus_before_grab == id) g_focus_before_grab = to;
    if (focused_surface == id) focused_surface = to ? to : 999u;
}

void endTab(const std::shared_ptr<IpcSocket>& tab) noexcept {
    std::vector<uint32_t> windows;
    for (const auto& [id, sock] : g_surface_clients)
        if (sock == tab) windows.push_back(id);
    for (const uint32_t id : windows) {
        RenderMessage bye{};
        bye.surface_id_ = id;
        bye.status_ = RenderMessageStatus::SurfaceClosed;
        (void)tab->sendSurely({reinterpret_cast<const uint8_t*>(&bye), sizeof(bye)});
        window_stack.removeWindow(id);
        windowLeft(id);
    }
    g_ending_tabs.push_back({tab, std::chrono::steady_clock::now() + std::chrono::seconds(2)});
    RebuildAndBroadcastWindowList(&window_stack);
    g_scene_dirty = true;
}

static uint32_t windowOf(const std::shared_ptr<IpcSocket>& s) noexcept {
    for (const auto& [id, sock] : g_surface_clients)
        if (sock == s && !g_subsurface_ids.contains(id) && !g_layer_surface_ids.contains(id)) return id;
    return 0;
}

namespace {
struct AskedTab {
    std::weak_ptr<IpcSocket> socket;
    bool window;
    std::chrono::steady_clock::time_point by;
};
std::vector<AskedTab> g_asked_tabs;                       // not answered yet
std::vector<std::weak_ptr<IpcSocket>> g_tabs_may_ask;     // (by connection: a window's id is used again)

bool sameTab(const std::weak_ptr<IpcSocket>& a, const std::shared_ptr<IpcSocket>& b) noexcept { return a.lock() == b; }

void tabWontAsk(const std::shared_ptr<IpcSocket>& tab) noexcept {
    std::erase_if(g_tabs_may_ask, [&](const auto& t) { return t.expired() || sameTab(t, tab); });
    std::erase_if(g_asked_tabs, [&](const AskedTab& a) { return a.socket.expired() || sameTab(a.socket, tab); });
}

// The tab in front in `tab`'s window: itself, or the one it's behind.
std::shared_ptr<IpcSocket> frontOf(const std::shared_ptr<IpcSocket>& tab) noexcept {
    for (const auto& t : FetchBroker::tabsOf(tab))
        if (const uint32_t id = windowOf(t); id && !window_stack.isTabHidden(id)) return t;
    return tab;
}

// Closes it without asking it (again), or its window, if no other tab of that asks.
void closeAskedTab(const std::shared_ptr<IpcSocket>& tab, bool window) noexcept {
    tabWontAsk(tab);
    const uint32_t id = windowOf(tab);
    if (!id) return;
    if (window || !FetchBroker::closeTab(frontOf(tab), FetchBroker::tabId(tab))) closeWindow(id);
}
}   // namespace

bool askTab(const std::shared_ptr<IpcSocket>& tab, bool window) noexcept {
    const uint32_t id = windowOf(tab);
    if (!id || std::ranges::none_of(g_tabs_may_ask, [&](const auto& t) { return sameTab(t, tab); })) return false;
    const auto asked = std::ranges::find_if(g_asked_tabs, [&](const AskedTab& a) { return sameTab(a.socket, tab); });
    if (asked != g_asked_tabs.end()) {        // (its time isn't made longer by clicking again)
        asked->window = asked->window || window;
        return true;
    }
    g_asked_tabs.push_back({tab, window, std::chrono::steady_clock::now() + std::chrono::seconds(2)});
    ImeService::finishTyping(tab);
    RenderMessage ask{};
    ask.surface_id_ = id;
    ask.status_ = RenderMessageStatus::CloseRequested;
    ask.stride_ = window ? 1u : 0u;
    (void)tab->sendSurely({reinterpret_cast<const uint8_t*>(&ask), sizeof(ask)});
    return true;
}

void tabAnswered(uint32_t surface_id, shared::TabClosing what, bool window) noexcept {
    const auto it = g_surface_clients.find(surface_id);
    if (it == g_surface_clients.end() || !it->second) return;
    const std::shared_ptr<IpcSocket> tab = it->second;
    switch (what) {
    case shared::TabClosing::GotIt:
        // (Not an answer yet: its page is asked next, by a script that may never end.)
        return;
    case shared::TabClosing::WontAsk:
        tabWontAsk(tab);
        return;
    case shared::TabClosing::MayAsk:
        if (std::ranges::none_of(g_tabs_may_ask, [&](const auto& t) { return sameTab(t, tab); })) g_tabs_may_ask.push_back(tab);
        return;
    case shared::TabClosing::Asking:
        std::erase_if(g_asked_tabs, [&](const AskedTab& a) { return a.socket.expired() || sameTab(a.socket, tab); });
        if (const auto front = frontOf(tab); front != tab) (void)FetchBroker::showTab(front, FetchBroker::Go::Id, FetchBroker::tabId(tab));
        return;
    case shared::TabClosing::Close:
        closeAskedTab(tab, window);
        return;
    }
}

bool askProgram(pid_t pid) noexcept {
    std::vector<uint32_t> ask;
    for (const auto& [id, sock] : g_surface_clients) {
        if (!sock || g_subsurface_ids.contains(id) || g_layer_surface_ids.contains(id) || peer::pid(sock->fd()) != pid) continue;
        if (g_close_requests.wouldAsk(id) || std::ranges::any_of(g_tabs_may_ask, [&, s = sock](const auto& t) { return sameTab(t, s); })) ask.push_back(id);
    }
    bool asked = false;
    for (const uint32_t id : ask) {
        const auto it = g_surface_clients.find(id);
        if (it == g_surface_clients.end()) continue;
        const std::shared_ptr<IpcSocket> client = it->second;
        const uint32_t front = windowOf(frontOf(client));       // (a tab behind another: it comes in front itself to ask)
        if (const uint32_t shown = front ? front : id) {
            window_stack.raiseToFocus(shown);
            focused_surface = shown;
        }
        if (g_close_requests.wouldAsk(id)) closeWindow(id);
        else (void)askTab(client, false);
        asked = true;
    }
    if (asked) {
        RebuildAndBroadcastWindowList(&window_stack);
        g_scene_dirty = true;
    }
    return asked;
}

void tabAsksOverdue() noexcept {
    if (g_asked_tabs.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    std::vector<AskedTab> late;
    std::erase_if(g_asked_tabs, [&](const AskedTab& a) {
        if (a.socket.expired()) return true;
        if (now < a.by) return false;
        late.push_back(a);
        return true;
    });
    for (const AskedTab& a : late)
        if (const auto tab = a.socket.lock()) {
            std::fprintf(stderr, "[tabs] window %u didn't say whether it can close: closed\n", windowOf(tab));
            closeAskedTab(tab, a.window);
        }
}

void tabGone(const std::shared_ptr<IpcSocket>& tab) noexcept {
    const uint32_t old_id = windowOf(tab);
    // (One waiting to be shown in its place needn't any more, while there's a place.)
    if (old_id) doSwaps([&](const WaitingSwap& s) { return s.old_id == old_id; });
    const auto others = FetchBroker::tabGone(tab);
    if (!old_id || others.empty()) return;
    std::vector<uint32_t> windows;
    for (const auto& s : others)
        if (const uint32_t id = windowOf(s)) windows.push_back(id);
    if (windows.empty() || !std::ranges::all_of(windows, [](uint32_t id) { return window_stack.isTabHidden(id); })) return;
    const uint32_t new_id = windows.front();
    const auto size = window_stack.inheritPlaceOf(new_id, old_id);
    if (!size) return;
    std::fprintf(stderr, "[tabs] window %u's process ended: window %u in its place\n", old_id, new_id);
    const auto focused = g_surface_clients.find(focused_surface);
    if (focused != g_surface_clients.end() && focused->second == tab) focused_surface = new_id;
    if (const auto before = g_surface_clients.find(g_focus_before_grab); before != g_surface_clients.end() && before->second == tab)
        g_focus_before_grab = new_id;
    const auto& to = g_surface_clients[new_id];
    RenderMessage cfg{};
    cfg.surface_id_ = new_id;
    cfg.status_ = RenderMessageStatus::ConfigureRequest;
    cfg.width_ = static_cast<uint32_t>(size->width_);
    cfg.height_ = static_cast<uint32_t>(size->height_);
    (void)to->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
    tellSeen(new_id, true);
}

static std::unordered_map<uint32_t, bool> g_told_seen;     // (not in it: seen, as all are at first)
void tellSeen(uint32_t surface_id, bool seen) noexcept {
    const auto client = g_surface_clients.find(surface_id);
    if (client == g_surface_clients.end() || !client->second) return;
    RenderMessage m{};
    m.surface_id_ = surface_id;
    m.status_ = RenderMessageStatus::Visibility;
    m.width_ = seen ? 1u : 0u;
    (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
    g_told_seen[surface_id] = seen;
}

void tellWhoIsSeen(bool anyone) noexcept {
    // (Out of sight for a moment, as another is dragged over it or while switching: not told.)
    using Clock = std::chrono::steady_clock;
    static std::unordered_map<uint32_t, Clock::time_point> since;
    const auto gone = [](const auto& t) { return !g_surface_clients.contains(t.first); };
    std::erase_if(g_told_seen, gone);
    std::erase_if(since, gone);
    const auto now = Clock::now();
    for (const auto& [id, shown] : window_stack.seenWindows()) {
        const auto told = g_told_seen.find(id);
        const bool was = told == g_told_seen.end() || told->second;
        if (anyone && shown) {
            since.erase(id);
            if (!was) tellSeen(id, true);
        } else if (was && now - since.try_emplace(id, now).first->second >= std::chrono::milliseconds(500)) {
            tellSeen(id, false);
        }
    }
}

void tellWhoIsInFront(bool anyone) noexcept {
    static std::unordered_map<uint32_t, bool> told;        // (not in it: not in front, as all are at first)
    std::erase_if(told, [](const auto& t) { return !g_surface_clients.contains(t.first); });
    // The window the keyboard is in: itself, or the one a part of it belongs to.
    uint32_t at = anyone ? focused_surface : 0;
    const auto& all = window_stack.getWindows();
    for (int deep = 0; deep < 8 && at; ++deep) {
        const auto w = std::ranges::find(all, at, &Window::surface_id_);
        if (w == all.end() || !w->is_subsurface_ || !w->parent_id_) break;
        at = w->parent_id_;
    }
    const auto owner = g_surface_clients.find(at);
    const auto whose = at && owner != g_surface_clients.end() ? owner->second : nullptr;
    const auto seen = window_stack.seenWindows();
    const bool a_window = std::ranges::any_of(seen, [&](const auto& s) { return s.first == at; });
    for (const auto& [id, shown] : seen) {
        const auto client = g_surface_clients.find(id);
        if (client == g_surface_clients.end() || !client->second) continue;
        // (A menu or a question of a program's own has the keyboard: the program's windows are still where the person is.)
        const bool front = whose && shown && (a_window ? id == at : client->second == whose);
        const auto was = told.find(id);
        if ((was != told.end() && was->second) == front) continue;
        RenderMessage m{};
        m.surface_id_ = id;
        m.status_ = RenderMessageStatus::InFront;
        m.width_ = front ? 1u : 0u;
        (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        told[id] = front;
        std::cerr << "[WM] Surface " << id << (front ? " is in front" : " is no longer in front") << " (keyboard at " << focused_surface << ")\n";
    }
}

void tellFullScreens(bool dark) noexcept {
    using Clock = std::chrono::steady_clock;
    struct Told {
        std::weak_ptr<IpcSocket> whom;          // the one that's been told, or is about to be
        std::optional<Clock::time_point> since;
        bool dark = false;
    };
    static Told sign_in, lock;
    const auto tell = [dark](Told& t, const std::shared_ptr<IpcSocket>& screen, uint32_t surface_id) {
        if (!screen || screen != t.whom.lock()) t = {screen, std::nullopt, false};   // (a new one: it takes itself to be seen)
        if (!screen) return;
        if (!dark) t.since.reset();
        else if (!t.since) t.since = Clock::now();
        if (dark == t.dark || (dark && Clock::now() - *t.since < std::chrono::seconds(2))) return;
        RenderMessage m{};
        m.surface_id_ = surface_id;
        m.status_ = RenderMessageStatus::Visibility;
        m.width_ = dark ? 0u : 1u;
        if (screen->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)})) t.dark = dark;
    };
    tell(sign_in, LoginService::greeterClient(), kShellSurfaceId);
    tell(lock, LockService::isLocked() ? LockService::lockscreenClient() : nullptr, kLockSurfaceId);
}

void endsOverdue() noexcept {
    if (g_ending_tabs.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(g_ending_tabs, [now](const EndingTab& e) {
        const auto tab = e.socket.lock();
        if (!tab) return true;          // (it ended)
        if (now < e.by) return false;
        // Its connection is still open at its end: the process it was made by is there
        // (so the pid is still that one's).
        pollfd p{tab->fd(), 0, 0};
        const bool gone = ::poll(&p, 1, 0) == 1 && (p.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        if (const pid_t pid = gone ? 0 : peer::pid(tab->fd()); pid > 0) {
            std::fprintf(stderr, "[tabs] process %d didn't end with its tab: ended\n", static_cast<int>(pid));
            (void)::kill(pid, SIGKILL);
        }
        return true;
    });
}
// Show the next frame whatever it holds (the display may not be showing ours).
bool g_show_whole = true;

// Seat activation gate. True while this session owns the seat; set false on
// SeatDisable (VT switched away) and true again on SeatEnable, both from
// xsessiond. The render timer skips compositing+flipping while inactive, so we
// never touch the GPU after DRM master has been handed to another VT.
bool g_seat_active = true;

// Native seat (default; XSESSIOND_NATIVE_VT=0 turns it off). xsessiond owns our VT: it does the
// switching handshake, takes DRM master away / gives it back, revokes input, and
// restores the console if we exit or crash. Set when it has taken the VT. Then
// Ctrl+Alt+Fn goes through it (in K_CODE the kernel won't switch on its own),
// and we don't grab the console keyboard ourselves (xsessiond already has).
XsessiondDeviceManager* g_native_vt = nullptr;

// Global socket path for consistent access
// The XBus socket: $XBUS_SOCKET, or the desktop's usual one. A headless run gets its own
// (the test harness sets it), so it can run beside the live desktop; main() exports it,
// and everything started from here (shell, apps, helpers, terminal sessions) inherits it.
const char* kSocketPath = [] {
    const char* env = std::getenv("XBUS_SOCKET");
    return env && *env ? env : "/tmp/freebsdx.sock";
}();

float cursor_x = 960.0f;
float cursor_y = 540.0f;
uint32_t focused_surface = 999;
uint32_t g_focus_before_grab = 0;
void focusShell() noexcept {
    if (focused_surface != 999u) g_focus_before_grab = focused_surface;
    focused_surface = 999u;
}


// Last cursor shape pushed to the DRM cursor plane (wp_cursor_shape enum; 1 =
// default arrow). Tracked so hover feedback only re-rasterizes on an actual
// change instead of on every pointer-motion event.
uint32_t g_cursor_shape = 1;
bool g_cursor_shape_ours = true;
uint32_t g_cursor_shape_asked = 1;

// The accessibility cursor size, as a factor. Combined with the output (HiDPI) scale when rasterising the
// DRM cursor glyph, so the effective scale is getOutputScale(0) * this.
float g_cursor_size_factor = 1.0f;
bool g_reduce_motion = false;
KeyFilters::Config g_key_filters;

// Whether a mouse button is currently held. While it is, pointer motion stays
// with the surface that owns the implicit grab (the focused surface) instead of
// following the surface under the cursor — matching pointer-grab semantics so a
// drag that strays outside the window keeps delivering to it.
bool g_pointer_button_down = false;

// The surface the pointer was last over (999 = shell/desktop). When it changes
// the compositor resets the cursor to the arrow so the newly-entered client
// re-asserts its own shape — clients only send on change, so without this the
// previous surface's cursor would linger over the new one.
uint32_t g_hover_surface = 999;

// The surface pointer input at this point belongs to: the shell where one of
// its popups is (shellregion), else the app window under it (nullopt over the
// bare desktop).
std::optional<uint32_t> pointerTarget(fbx::xkit::Offset p) {
    if (shellregion::contains(p.x_, p.y_) && g_surface_clients.contains(999u)) return 999u;
    // The second screen's taskbar, as the first one is over the windows.
    if (!window_stack.cover() && window_stack.onSecondBar(p) && g_surface_clients.contains(shared::kSecondBarSurfaceId))
        return shared::kSecondBarSurfaceId;
    // The taskbar is over the windows that reach under it, except over a full-screen one in use.
    const auto& outs = window_stack.outputLayout();
    if (!window_stack.cover() && !outs.empty() && p.x_ >= 0.0f && p.x_ < outs[0].width_ && p.y_ >= outs[0].height_ - kDockHeight &&
        g_surface_clients.contains(999u)) return 999u;
    // The desktop's popups, lifted over the windows (#39).
    if (window_stack.lifted(p) && g_surface_clients.contains(shared::kDesktopSurfaceId)) return shared::kDesktopSurfaceId;
    if (auto hit = window_stack.bodyHitTest(p)) return hit;
    // The bare desktop: its icons' (#39), unless one of the shell's popups is open, which a
    // press there closes.
    if (desktopTakesPresses()) return shared::kDesktopSurfaceId;
    // (Not on a question of the desktop's: signing out waits for its answer, and says so in
    // a popup of the shell's, which kept the press from it.)
    if (window_stack.droppedAt(p) && g_surface_clients.contains(shared::kDesktopSurfaceId)) return shared::kDesktopSurfaceId;
    return std::nullopt;
}

// Modifier bitmask (Shift=1, Ctrl=2, Alt=4, Super=8) from the most recent
// pointer motion, so the drag-and-drop cursor can pick copy (Ctrl) vs move.
uint32_t g_pointer_modifiers = 0;

}  // namespace fbx::xserver::compositor
