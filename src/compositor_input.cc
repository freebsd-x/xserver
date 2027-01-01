// The compositor: input routing (keyboard, pointer, shortcuts, focus). Moved out of main() (review #8);
// compositor_loop.h says how the parts fit together.

#include "xserver/window_switcher.h"
#include "xserver/administers.h"
#include "xserver/open_files_service.h"
#include "xserver/compositor_loop.h"
#include "xserver/compositor_state.h"
#include <cstdio>
#include "xserver/fs_noexcept.h"
#include "xserver/key_repeat.h"
#include "xserver/idle_policy.h"
#include "xserver/fetch_broker.h"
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
#include "xserver/swipe_gesture.h"

extern "C" char** environ;  // POSIX doesn't guarantee a header declares it
namespace shared = fbx::shared; // allows shared::XYZ qualified access
using namespace fbx::shared;    // allows unqualified Logger, RenderMessage, etc.
using namespace fbx::xserver;
using namespace fbx::xwayland;
using namespace fbx;
namespace fbx::xserver { bool SendToShell(const shared::XBusMessage&); }   // xbus_dispatcher.cc
namespace fbx::xserver { extern void (*g_open_start)(); }                         // xbus_dispatcher.cc
using namespace fbx::xserver::compositor;

namespace fbx::xserver::compositor {

// The title button at a point, and its window's id. None where the point is for something
// else: a window over it, one of the shell's popups, the window's edge (a maximized
// window has no edge to drag, so its close button reaches the corner of the screen).
static std::pair<uint32_t, TitleButton> titleButtonAt(fbx::xkit::Offset at) noexcept {
    constexpr std::pair<uint32_t, TitleButton> kNone{0u, TitleButton::None};
    const auto id = window_stack.hitTest(at);
    if (!id || window_stack.bodyHitTest(at) != id || pointerTarget(at) != id) return kNone;
    const auto& wins = window_stack.getWindows();
    const auto w = std::find_if(wins.begin(), wins.end(), [&](const Window& o) { return o.surface_id_ == *id; });
    if (w == wins.end() || w->is_subsurface_) return kNone;
    const TitleButton b = buttonAt(frameWidth(*w), w->barHeight(), at.x_ - w->position_.x_,
                                   at.y_ - (w->position_.y_ - w->barAbove()));
    if (b == TitleButton::None || (!w->is_maximized_ && window_stack.resizeHitTest(at))) return kNone;
    return {*id, b};
}

// Whether a press on a window's title bar is the second of two, quickly, in one place.
static bool isDoubleClick(uint32_t window, fbx::xkit::Offset at) noexcept {
    using Clock = std::chrono::steady_clock;
    static uint32_t last = 0;
    static fbx::xkit::Offset where{0, 0};
    static Clock::time_point when{};
    const auto now = Clock::now();
    const bool twice = window == last && now - when < std::chrono::milliseconds(500) &&
                       std::abs(at.x_ - where.x_) <= 4.0f && std::abs(at.y_ - where.y_) <= 4.0f;
    last = twice ? 0 : window;   // (a third starts over)
    where = at;
    when = now;
    return twice;
}

TitleButton updateHoveredButton(CompositorContext& c, bool resizing) noexcept {
    const bool busy = resizing || GetDnDState().active || window_stack.isDragging() || LockService::isLocked();
    const auto [of, button] = busy ? std::pair{0u, TitleButton::None} : titleButtonAt({cursor_x, cursor_y});
    if (c.comp && c.comp->setHoveredButton(of, button)) g_scene_dirty = true;
    return button;
}

// Shared pointer-motion processing — active-resize drive, server-side
// hover-cursor arbitration, and the hardware cursor move — run for both real
// (libinput) and injected input so injected motion drives the same cursor
// logic. Assumes cursor_x/cursor_y are already updated. The cursor-shape
// *decision* runs regardless of drm_ptr (so it is observable in headless);
// only the DRM plane update and hardware cursor move are guarded.
// ── The pointer held by a window (ShellOpcode::PointerHold) ──
static uint32_t g_pointer_held_by = 0;   // its surface; 0: nobody's

static void tellPointerOver(uint32_t client_of, uint32_t surface) noexcept;
static bool isBridges(uint32_t surface) noexcept;

static void sayPointerHeld(uint32_t surface, bool on) {
    const auto client = g_surface_clients.find(surface);
    if (client == g_surface_clients.end() || !client->second) return;
    shared::FullscreenRequest r{surface, on ? 1u : 0u};
    shared::XBusMessage m{};
    m.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::PointerHeld);
    std::strncpy(m.service_name_, "com.freebsdx.Shell", sizeof(m.service_name_) - 1);
    std::memcpy(m.payload_, &r, sizeof(r));
    (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

// The window a surface is in: a Wayland program draws some in parts, and a part is what's
// pointed at.
uint32_t windowHolding(uint32_t surface) noexcept {
    for (int deep = 0; deep < 8; ++deep) {
        const auto& all = window_stack.getWindows();
        const auto w = std::ranges::find(all, surface, &Window::surface_id_);
        if (w == all.end() || !w->is_subsurface_ || !w->parent_id_) break;
        surface = w->parent_id_;
    }
    return surface;
}

// Only the window in use can, with nothing of the desktop's over it.
static bool mayHoldPointer(uint32_t surface) {
    return windowHolding(focused_surface) == windowHolding(surface) && surface != 999u && surface != 998u && surface != shared::kDesktopSurfaceId &&
           g_surface_clients.contains(surface) && !LockService::isLocked() && !LoginService::isGreeterActive() && !shellPopupOpen();
}

void holdPointer(uint32_t surface, bool on) noexcept {
    if (!on) {
        if (g_pointer_held_by != surface || !surface) return;
        g_pointer_held_by = 0;
        sayPointerHeld(surface, false);
        return;
    }
    // (Not in the middle of a drag, nor while the pointer's somewhere else.)
    if (!mayHoldPointer(surface) || GetDnDState().active || window_stack.isDragging() || windowHolding(pointerTarget({cursor_x, cursor_y}).value_or(999u)) != windowHolding(surface)) {
        sayPointerHeld(surface, false);
        return;
    }
    if (g_pointer_held_by && g_pointer_held_by != surface) sayPointerHeld(g_pointer_held_by, false);
    g_pointer_held_by = surface;
    sayPointerHeld(surface, true);
}

uint32_t pointerHeldBy() noexcept {
    if (g_pointer_held_by && !mayHoldPointer(g_pointer_held_by)) holdPointer(g_pointer_held_by, false);
    return g_pointer_held_by;
}

static void cancelDrag() noexcept {
    const auto drag = GetDnDState();
    ClearDnDState();
    if (const auto on = g_surface_clients.find(drag.current_target); on != g_surface_clients.end()) {
        DnDSendToClient(on->second, shared::DnDOpcode::DragLeave, 0.0f, 0.0f, drag.mime_type);
        tellPointerOver(drag.current_target, 0);
    }
    DnDSendToClient(drag.source_client, shared::DnDOpcode::DragEnd, 0.0f, 0.0f, drag.mime_type);
}

void processPointerMotion(CompositorContext& c) noexcept {
    [[maybe_unused]] auto& comp = c.comp;
    [[maybe_unused]] auto& drm_ptr = c.drm_ptr;
    [[maybe_unused]] auto& loop = c.loop;
    // DnD: update the target surface under the cursor (drives copy/move/no_drop
    // and the DragEnter/DragLeave delivered to clients).
    {
        auto& dnd = GetDnDState();
        if (dnd.active) {
            fbx::xkit::Offset dpos{cursor_x, cursor_y};
            uint32_t new_target = window_stack.bodyHitTest(dpos).value_or(UINT32_MAX);
            // Over no window: the desktop's icons, if they're there (#39).
            if (new_target == UINT32_MAX && g_surface_clients.contains(shared::kDesktopSurfaceId) &&
                !(shellregion::contains(dpos.x_, dpos.y_)))
                new_target = shared::kDesktopSurfaceId;
            if (windowHolding(new_target) == dnd.source_surface && !dnd.from_files)
                new_target = UINT32_MAX;  // ignore drops back on the source (Files has places in its window)
            if (new_target != dnd.current_target || (new_target != UINT32_MAX && isBridges(new_target))) {
                const bool moved = new_target == dnd.current_target;
                if (!moved && dnd.current_target != UINT32_MAX &&
                    g_surface_clients.contains(dnd.current_target)) {
                    DnDSendToClient(g_surface_clients[dnd.current_target],
                        shared::DnDOpcode::DragLeave, 0.0f, 0.0f, dnd.mime_type);
                    tellPointerOver(dnd.current_target, 0);
                }
                if (new_target != UINT32_MAX &&
                    g_surface_clients.contains(new_target)) {
                    const auto at = window_stack.windowOrigin(new_target);
                    const float rx = cursor_x - at.x_, ry = cursor_y - at.y_;
                    DnDSendToClient(g_surface_clients[new_target],
                        shared::DnDOpcode::DragEnter, rx, ry, dnd.mime_type);
                    if (!moved) tellPointerOver(new_target, new_target);
                }
                dnd.current_target = new_target;
            }
        }
    }

    auto resize_res = window_stack.updateResize({cursor_x, cursor_y});
    if (resize_res) {
        auto [rsid, rsize] = *resize_res;
        // (One that resizes when told is told in the frame loop, at its own pace.)
        if (g_surface_clients.contains(rsid) && !window_stack.resizes(rsid)) {
            RenderMessage cfg{
                .surface_id_ = rsid,
                .status_     = RenderMessageStatus::ConfigureRequest,
                .width_      = static_cast<uint32_t>(rsize.width_),
                .height_     = static_cast<uint32_t>(rsize.height_)
            };
            (void)g_surface_clients[rsid]->sendSurely(
                {reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
        }
    }

    const TitleButton button = updateHoveredButton(c, resize_res.has_value());

    uint32_t want = g_cursor_shape;
    if (GetDnDState().active) {
        // Reflect the drag-and-drop operation: no valid drop target under the
        // pointer → not-allowed; over a target → copy (Ctrl held) or move.
        if (GetDnDState().current_target == UINT32_MAX)
            want = 14;  // no_drop
        else
            want = (g_pointer_modifiers & 2u) ? 12u : 13u;  // Ctrl=copy, else move
    } else if (resize_res) {
        // active resize — keep the cursor chosen on hover
    } else if (window_stack.isDragging()) {
        want = 1;   // default arrow while moving a window
    } else if (button != TitleButton::None) {
        want = 1;
    } else if (auto rh = window_stack.resizeHitTest({cursor_x, cursor_y})) {
        uint32_t e = rh->second;  // edge bitmask: L=4 R=8 B=2
        if      (e == (2u | 8u)) want = 23;  // bottom-right → se_resize
        else if (e == (2u | 4u)) want = 24;  // bottom-left  → sw_resize
        else if (e & 4u)         want = 25;  // left         → w_resize
        else if (e & 8u)         want = 18;  // right        → e_resize
        else if (e & 2u)         want = 22;  // bottom       → s_resize
    } else {
        auto hit = pointerTarget({cursor_x, cursor_y});
        uint32_t hov = hit.value_or(UINT32_MAX);
        bool crossed = (hov != g_hover_surface);
        g_hover_surface = hov;
        // Over the bare desktop no app owns the cursor, so it must revert to
        // the default arrow — otherwise a cursor a client last set (e.g. an
        // I-beam) or one of ours (a drag's, an edge's) stays stuck there. Also
        // reset when crossing onto a new surface. (One the app itself asked for
        // stays, a closed hand or an edge's arrows too; and it's back when the pointer
        // comes from the window's own edge or title bar, as the app asks only once.)
        if (!hit || crossed) g_cursor_shape_asked = 1;
        if (!hit || crossed || g_cursor_shape_ours) want = g_cursor_shape_asked;
    }
    if (want != g_cursor_shape) {
        g_cursor_shape = want;
        g_cursor_shape_ours = true;
        if (drm_ptr) drm_ptr->setCursorShape(want, window_stack.getOutputScale(0) * g_cursor_size_factor);
    }

    if (comp) comp->updateCursorPosition(cursor_x, cursor_y);
    if (drm_ptr) {
        const auto& layout = window_stack.outputLayout();
        for (size_t i = 0; i < drm_ptr->outputs().size() && !layout.empty(); ++i) {
            const auto& at = layout[i < layout.size() ? i : 0];      // (the same on both: there too)
            float sc = at.scale_;
            int32_t lx = static_cast<int32_t>((cursor_x - at.x_offset_) * sc);
            int32_t ly = static_cast<int32_t>(cursor_y * sc);
            drm_ptr->moveCursor(i, lx, ly);
        }
    }
}

// The user closes window id. An app that asks to be asked (kAsksToClose) is sent
// CloseRequested and closes it itself when it's ready: true, and the caller leaves
// the window be. (One that hangs is closed after all: CloseRequests.)
static bool askedToClose(uint32_t id) {
    if (!g_surface_clients.contains(id) ||
        g_close_requests.onClose(id, CloseRequests::Clock::now()) != CloseRequests::Do::Ask)
        return false;
    ImeService::finishTyping(g_surface_clients[id]);
    RenderMessage ask{};
    ask.surface_id_ = id;
    ask.status_ = RenderMessageStatus::CloseRequested;
    (void)g_surface_clients[id]->sendSurely({reinterpret_cast<const uint8_t*>(&ask), sizeof(ask)});
    return true;
}

// As its title bar's close button: its app is asked, or it's told and the window goes.
void closeWindow(uint32_t id) {
    if (id == 0 || id == 999 || id == 998 || id == shared::kDesktopSurfaceId || id == shared::kSecondBarSurfaceId ||
        !g_surface_clients.contains(id) || askedToClose(id)) return;   // (asked: its app closes it)
    // A Browser window: every tab of it goes, those behind too, and their processes are
    // seen to end, whatever their pages are doing.
    if (const auto front = g_surface_clients[id]; front && !g_subsurface_ids.contains(id) && peer::isOneOf(front->fd(), {"browser", "xwebview"})) {
        // (One at a time, the one in front first: each that says it can go closes the window
        // again, until none asks.)
        if (askTab(front, true)) return;
        for (const auto& tab : FetchBroker::tabsOf(front))
            if (askTab(tab, true)) return;
        const auto others = FetchBroker::windowClosed(front);
        for (const auto& tab : others) endTab(tab);
        endTab(front);
        return;
    }
    RenderMessage close_msg{};
    close_msg.surface_id_ = id;
    close_msg.status_ = RenderMessageStatus::SurfaceClosed;
    (void)g_surface_clients[id]->sendSurely({reinterpret_cast<const uint8_t*>(&close_msg), sizeof(close_msg)});
    window_stack.removeWindow(id);
    windowLeft(id);
    RebuildAndBroadcastWindowList(&window_stack);       // (its taskbar button stayed)
    g_scene_dirty = true;
}

static bool isBrowser(uint32_t surface_id) noexcept {
    const auto it = g_surface_clients.find(surface_id);
    return it != g_surface_clients.end() && it->second && peer::isOneOf(it->second->fd(), {"browser", "xwebview"});
}

// The Browser's keys for its tabs: Ctrl+W, Ctrl+Tab, Ctrl+Shift+Tab, Ctrl+1..9. Ours, so
// that a page that's busy or hangs can be left or closed by them too. True: the client
// isn't sent it.
static bool tabKey(const shared::InputMessage& msg) noexcept {
    constexpr int kW = 17, kTab = 15, k1 = 2, k9 = 10;
    constexpr uint32_t kShift = 1, kCtrl = 2, kOthers = 4 | 8;
    if (msg.type_ != InputEventType::KeyPress || msg.value_b_ == 0 || !(msg.modifiers_ & kCtrl) || (msg.modifiers_ & kOthers)) return false;
    const int key = msg.value_a_;
    if (key != kW && key != kTab && !(key >= k1 && key <= k9)) return false;
    if (!isBrowser(focused_surface)) return false;
    const auto shown = g_surface_clients[focused_surface];
    using Go = FetchBroker::Go;
    if (key == kTab) return FetchBroker::showTab(shown, (msg.modifiers_ & kShift) ? Go::Before : Go::Next);
    if (msg.value_b_ == KeyRepeat::kRepeatState) return true;   // (held down: not one tab after another)
    if (key == kW) {
        if (!FetchBroker::closeTab(shown, FetchBroker::tabId(shown))) closeWindow(focused_surface);   // (its only tab)
    } else if (key == k9) {
        (void)FetchBroker::showTab(shown, Go::Last);
    } else {
        (void)FetchBroker::showTab(shown, Go::Place, static_cast<uint32_t>(key - k1));
    }
    return true;
}

// A click on a tab shows it, for the same reason. The client gets the button too (it may
// be about to drag the tab along the row: that moves it, and isn't a click).
static void tabShowClick(const shared::InputMessage& msg, fbx::xkit::Offset at) noexcept {
    static std::optional<WindowStack::TabHit> pressed;
    if (msg.value_a_ != 272 /* BTN_LEFT */) return;
    auto hit = window_stack.tabHitTest(at);
    if (hit && (hit->cross || pointerTarget(at) != hit->surface_id)) hit.reset();
    if (msg.value_b_ != 0) {
        if (hit)   // (the window's edge above them is to resize it by)
            for (const Window& w : window_stack.getWindows())
                if (w.surface_id_ == hit->surface_id && !w.is_maximized_ && window_stack.resizeHitTest(at)) { hit.reset(); break; }
        pressed = hit;
        return;
    }
    const auto was = std::exchange(pressed, std::nullopt);
    if (!was || !hit || *was != *hit || was->from != hit->from || !isBrowser(hit->surface_id)) return;
    (void)FetchBroker::showTab(g_surface_clients[hit->surface_id], FetchBroker::Go::Id, hit->tab);
}

// A tab's close sign, or the middle button on a tab, in a title bar a client draws itself
// (protocol.h's BarTab): ours, as the window's own buttons are, so a page that's busy or
// hangs can't keep its tab open. Closed on letting go where it was pressed. True: the
// client isn't sent it.
static bool tabCloseClick(const shared::InputMessage& msg, fbx::xkit::Offset at) noexcept {
    static WindowStack::TabHit pressed;
    static int button = 0;
    constexpr int kLeft = 272, kMiddle = 274;
    const auto under = [&]() -> std::optional<WindowStack::TabHit> {
        const auto hit = window_stack.tabHitTest(at);
        if (!hit || pointerTarget(at) != hit->surface_id || !(hit->cross || msg.value_a_ == kMiddle)) return std::nullopt;
        for (const Window& w : window_stack.getWindows())
            if (w.surface_id_ == hit->surface_id && !w.is_maximized_ && window_stack.resizeHitTest(at)) return std::nullopt;
        return hit;
    };
    if (msg.value_b_ != 0) {
        if (msg.value_a_ != kLeft && msg.value_a_ != kMiddle) return false;
        const auto hit = under();
        button = hit ? msg.value_a_ : 0;
        if (!hit) return false;
        pressed = *hit;
        focused_surface = hit->surface_id;
        window_stack.raiseToFocus(hit->surface_id);
        g_scene_dirty = true;
        return true;
    }
    if (button == 0 || msg.value_a_ != button) return false;
    const bool same = under() == pressed;
    button = 0;
    const auto shown = g_surface_clients.find(pressed.surface_id);
    if (!same || shown == g_surface_clients.end()) return true;
    const auto client = shown->second;
    if (!FetchBroker::closeTab(client, pressed.tab)) closeWindow(pressed.surface_id);   // (its only tab)
    return true;
}

void minimizeWindow(uint32_t id) {
    window_stack.minimizeWindow(id);
    windowLeft(id);                            // (nor does a popup give the keys back to a window that's out of sight)
    g_scene_dirty = true;
}

static void sendInput(const IpcSocket& to, const shared::InputMessage& m) noexcept;
static uint32_t g_pointer_over = 0;   // the window that hears where the pointer is
// The bridge has many windows on one connection, so it has to be told which one the
// pointer is over. Apps have the one and need no telling.
static void tellBridge(InputEventType what, uint32_t client_of, uint32_t surface) noexcept {
    const auto it = g_surface_clients.find(client_of);
    if (it == g_surface_clients.end() || !it->second || !peer::isOneOf(it->second->fd(), {"xwayland-bridge"})) return;
    shared::InputMessage over{};
    over.type_ = what;
    over.value_a_ = static_cast<int32_t>(surface);
    sendInput(*it->second, over);
}

static void tellPointerOver(uint32_t client_of, uint32_t surface) noexcept { tellBridge(InputEventType::PointerSurface, client_of, surface); }

// Something's dragged over a window of the bridge's: on which of them, and, as it's for the
// page or the program in it to say where it may be dropped, each move (entering again).
static bool isBridges(uint32_t surface) noexcept {
    const auto it = g_surface_clients.find(surface);
    return it != g_surface_clients.end() && it->second && peer::isOneOf(it->second->fd(), {"xwayland-bridge"});
}
// (With two of its windows open, what was typed after Alt+Tab went to the one clicked last,
// and to none once that was closed.)
void tellKeyboardOver() noexcept {
    static uint32_t with = 0;
    if (focused_surface == with) return;
    // (Between two of the same bridge's, only where it is now: told that no window had it for a
    // moment, Chromium closed the drop-down a choice was being clicked in.)
    const auto of = [](uint32_t id) { const auto it = g_surface_clients.find(id); return it == g_surface_clients.end() ? nullptr : it->second.get(); };
    if (!of(with) || of(with) != of(focused_surface)) tellBridge(InputEventType::KeyboardSurface, with, 0);
    with = focused_surface;
    tellBridge(InputEventType::KeyboardSurface, with, with);
}

// The person's last press or Enter, unless something else was typed since: what comes to the
// front within a few seconds is what they opened, and takes nobody's typing.
static std::chrono::steady_clock::time_point g_opened_something{};
static bool justOpenedSomething() noexcept {
    return g_opened_something.time_since_epoch().count() != 0 &&
           std::chrono::steady_clock::now() - g_opened_something < std::chrono::seconds(10);
}

// A program moves or sizes its window by the title bar or the edge it draws: from here on
// the pointer is ours, till the button's let go (and the program is told it left). Only
// while the button is down: nothing would end it.
static bool takePointerFor(uint32_t id) noexcept {
    if (!g_pointer_button_down || windowHolding(focused_surface) != id || window_stack.isDragging() || window_stack.isResizing() ||
        window_stack.isFullscreen(id)) return false;
    tellPointerOver(g_pointer_over, 0);
    g_pointer_over = 0;
    return true;
}
void windowAskedToResize(uint32_t id, uint32_t edges) noexcept {
    if (takePointerFor(id)) window_stack.startResize(id, {cursor_x, cursor_y}, edges);
}
void windowAsked(uint32_t id, shared::WindowAsk what) noexcept {
    switch (what) {
        case shared::WindowAsk::Maximize:   window_stack.setMaximized(id, true);  break;
        case shared::WindowAsk::Unmaximize: window_stack.setMaximized(id, false); break;
        case shared::WindowAsk::Minimize:   minimizeWindow(id);                   break;
        case shared::WindowAsk::Move:       if (takePointerFor(id)) window_stack.startDrag(id, {cursor_x, cursor_y}); break;
        case shared::WindowAsk::OwnFrame:   window_stack.setOwnFrame(id, true);   break;
        case shared::WindowAsk::OurFrame:   window_stack.setOwnFrame(id, false);  break;
        case shared::WindowAsk::Front:
            if (!justOpenedSomething() || LockService::isLocked()) break;
            focused_surface = id;
            window_stack.raiseToFocus(id);
            RebuildAndBroadcastWindowList(&window_stack);
            break;
    }
    g_scene_dirty = true;
}

// The buttons held down: one let go while another is held (a right click in the middle of a
// drag) doesn't end what the other's doing.
static std::unordered_set<int32_t> g_buttons_held;
static void noteButton(const shared::InputMessage& msg) {
    if (msg.type_ != InputEventType::MouseButton || msg.value_a_ < 272 /* BTN_LEFT, the first */) return;
    if (msg.value_b_ != 0) g_buttons_held.insert(msg.value_a_);
    else g_buttons_held.erase(msg.value_a_);
    g_pointer_button_down = !g_buttons_held.empty();
}
// Locked, or the sign-in screen: the button's letting go is theirs to hear, so what was being
// moved, sized or dragged ends here. (It stuck to the pointer after unlocking.)
static void letGoOfAll() noexcept {
    g_buttons_held.clear();
    g_pointer_button_down = false;
    if (window_stack.isDragging()) window_stack.endDrag();
    if (window_stack.isResizing()) window_stack.endResize();
    if (GetDnDState().active) cancelDrag();
}

static WindowSwitcher g_switcher;
static SwipeGesture g_swipe;
static std::array<DesktopShown, WindowStack::kDesks> g_desktops_shown;   // (each workspace its own)
static DesktopShown& desktopShown() { return g_desktops_shown[window_stack.desk()]; }
static std::vector<uint32_t> idsOf(const std::vector<const Window*>& windows) {
    std::vector<uint32_t> ids;
    for (const Window* w : windows) ids.push_back(w->surface_id_);
    return ids;
}
// The desktop shown: every window that's out put away (into its taskbar button), and
// remembered, to come back as it was, the one in front in front.
static void showDesktop(const char* how = "Swipe down") {
    std::vector<uint32_t> out;
    for (const Window* w : window_stack.openWindows())
        if (!w->is_minimized_) out.push_back(w->surface_id_);
    if (out.empty()) return;
    for (uint32_t id : out) minimizeWindow(id);
    desktopShown().hide(out);
    RebuildAndBroadcastWindowList(&window_stack);
    std::cout << "[wm] " << how << ": the desktop shown (" << out.size() << " windows put away)\n";
}
// Whether it's shown still: not once a window has been opened or brought back over it (the
// next time puts that one away too; the others came back instead).
static bool desktopStillShown() {
    for (const Window* w : window_stack.openWindows())
        if (!w->is_minimized_) desktopShown().forget();
    return desktopShown().on();
}
static void putWindowsBack(const char* how = "Swipe up") {
    const auto back = desktopShown().putBack([](uint32_t id) {
        for (const Window* w : window_stack.openWindows())
            if (w->surface_id_ == id) return w->is_minimized_;
        return false;
    });
    for (uint32_t id : back) window_stack.raiseToFocus(id);
    if (!back.empty()) {
        focused_surface = back.back();
        g_scene_dirty = true;
        RebuildAndBroadcastWindowList(&window_stack);
    }
    std::cout << "[wm] " << how << ": " << back.size() << " windows back\n";
}

// Another workspace in view; `with` (0: none): that window goes there too. The one in front there
// is in use then, or with none the desktop.
void goToWorkspace(uint32_t workspace, uint32_t with) {
    const auto to = static_cast<uint8_t>(std::min<uint32_t>(workspace, 255));
    if (to >= WindowStack::kDesks || LockService::isLocked()) return;
    endSwitcher();
    if (AllWindowsShown()) SendAllWindows(false);
    const uint32_t moved = with && window_stack.isOpen(with) && window_stack.moveToDesk(with, to) ? with : 0;
    if (with && !moved) return;                              // (nothing to take along)
    if (!window_stack.goToDesk(to)) return;
    if (moved) window_stack.raiseToFocus(moved);
    g_focus_before_grab = 0;
    const auto open = window_stack.openWindows();
    focused_surface = !open.empty() && !open.front()->is_minimized_ ? open.front()->surface_id_ : 999u;
    g_scene_dirty = true;
    std::cout << "[wm] Workspace " << to + 1 << (moved ? ", with the window in use\n" : "\n");
}

void endSwitcher() {
    if (!g_switcher.on()) return;
    g_switcher.cancel();
    SendSwitcherEnd();
}

void assistantListen() {
    InputMessage listen{};
    listen.type_ = InputEventType::AssistantListen;
    if (g_surface_clients.contains(999u))
        (void)g_surface_clients[999u]->sendSurely({reinterpret_cast<const uint8_t*>(&listen), sizeof(listen)});
}

// One input event from libinput or injected (VNC, the headless harness):
// shortcuts, focus, pointer routing, delivery to the right surface.
// To a window that's too busy to read, too: what's typed and clicked waits for it. (A mouse's
// moves alone fill its queue in seconds, and what came after them was lost.)
static void sendInput(const IpcSocket& to, const shared::InputMessage& m) noexcept {
    (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, m.type_ == InputEventType::MouseMove);
}

void handleInput(CompositorContext& c, shared::InputMessage& msg) {
    [[maybe_unused]] auto& comp = c.comp;
    [[maybe_unused]] auto& seat = c.seat;
    [[maybe_unused]] auto& input = c.input;
    [[maybe_unused]] const uint32_t screen_w = c.screen_w;
    [[maybe_unused]] const uint32_t screen_h = c.screen_h;
    // --- Any input: not idle ---
    static bool super_woke = false;   // Super did: its release isn't for the launcher
    // A dark screen: a mouse that only trembles doesn't wake it (idle::Tremor).
    static fbx::xserver::idle::Tremor tremor;
    if (msg.type_ == InputEventType::MouseMove && IdleService::phase() == idle::Phase::Off &&
        tremor.ignore(msg.value_a_, msg.value_b_, fbx::xserver::idle::Tremor::Clock::now()))
        return;
    char why[64];
    switch (msg.type_) {
    case InputEventType::MouseMove: std::snprintf(why, sizeof why, "the pointer moving (%d,%d)", msg.value_a_, msg.value_b_); break;
    case InputEventType::MouseButton: std::snprintf(why, sizeof why, "button %d", msg.value_a_); break;
    case InputEventType::KeyPress: std::snprintf(why, sizeof why, "key %d (%s)", msg.value_a_, msg.value_b_ ? "down" : "up"); break;
    case InputEventType::MouseWheel: std::snprintf(why, sizeof why, "the wheel (%d,%d)", msg.value_a_, msg.value_b_); break;
    default: std::snprintf(why, sizeof why, "input of type %u (%d,%d)", static_cast<unsigned>(msg.type_), msg.value_a_, msg.value_b_); break;
    }
    const bool woke = IdleService::noteInput(why);
    if (msg.type_ == InputEventType::KeyPress && msg.value_b_ != 0) super_woke = woke && SuperTap::isSuper(static_cast<uint32_t>(msg.value_a_));
    if (woke) {   // it woke a dark screen, no more
        if (msg.value_b_ == 0) noteButton(msg);
        return;
    }
    if (LoginService::isGreeterActive() || LockService::isLocked()) letGoOfAll();
    if (msg.value_b_ != 0 && msg.type_ == InputEventType::MouseButton) g_opened_something = std::chrono::steady_clock::now();
    if (msg.value_b_ != 0 && msg.type_ == InputEventType::KeyPress && !SuperTap::isSuper(static_cast<uint32_t>(msg.value_a_))) {
        const bool enter = msg.value_a_ == 28 || msg.value_a_ == 96;   // KEY_ENTER, KEY_KPENTER
        g_opened_something = enter ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    }
    if (msg.type_ == InputEventType::LauncherToggle && super_woke) return;
    if (msg.type_ == InputEventType::KeyPress)
        g_key_repeat.note(msg, fbx::xserver::KeyRepeat::Clock::now());

    // --- Ctrl+Alt+F1..F12: switch VT (native seat only). Before the greeter /
    // lock redirects, so it works from those too (another VT asks for its own
    // login). The key never reaches a client. ---
    if (g_native_vt && msg.type_ == InputEventType::KeyPress && msg.value_b_ != 0 &&
        (msg.modifiers_ & 6) == 6 /* Ctrl+Alt */) {
        const int key = msg.value_a_;
        const int vt = (key >= 59 && key <= 68) ? key - 58          // KEY_F1..F10
                     : (key == 87 || key == 88) ? key - 76          // KEY_F11, F12
                     : 0;
        if (vt) {
            // A console is a shell in no sandbox: for one who administers the computer.
            // (The sign-in screen's own, with nobody signed in, still goes: it asks who.)
            if (!fbx::xserver::administers()) return;
            if (auto r = g_native_vt->switchVt(vt); !r)
                LOG_WARN("[seat] switch to VT {} failed: {}", vt, r.error().message());
            return;
        }
    }

    // Always track the hardware cursor on pointer motion, even
    // when input is redirected to the greeter or lock screen —
    // otherwise the cursor freezes on those screens (it's a DRM
    // plane the compositor owns, not the client's to move).
    if (msg.type_ == InputEventType::MouseMove &&
        (LoginService::isGreeterActive() || LockService::isLocked())) {
        std::tie(cursor_x, cursor_y) = window_stack.keepPointer(cursor_x + static_cast<float>(msg.value_a_),
                                                                cursor_y + static_cast<float>(msg.value_b_), true);
        g_pointer_modifiers = msg.modifiers_;
        processPointerMotion(c);
    }

    // ── While login greeter is active, redirect all input to it ────────────
    if (LoginService::isGreeterActive()) {
        auto greeter = LoginService::greeterClient();
        if (greeter) {
            // The greeter is a fullscreen surface at the origin,
            // and its client treats incoming mouse coordinates as
            // absolute (surface-local). libinput motion is a
            // *relative* delta, though, so forward the tracked
            // absolute cursor position instead — otherwise the
            // greeter's cursor stays pinned near (0,0) and clicks
            // can't land on fields (e.g. the password box).
            shared::InputMessage gm = msg;
            if (gm.type_ == InputEventType::MouseMove) {
                gm.value_a_ = static_cast<int32_t>(cursor_x);
                gm.value_b_ = static_cast<int32_t>(cursor_y);
            }
            sendInput(*greeter, gm);
            return;   // next event
        }
    }

    // --- While locked, redirect all input to the lock screen ---
    if (LockService::isLocked()) {
        // Allow media keys through even while locked
        bool is_media_key =
            msg.type_ == InputEventType::AudioVolumeUp   ||
            msg.type_ == InputEventType::AudioVolumeDown ||
            msg.type_ == InputEventType::AudioMute       ||
            msg.type_ == InputEventType::BrightnessUp    ||
            msg.type_ == InputEventType::BrightnessDown;
        if (!is_media_key) {
            // With no lock screen (starting, or it died) nobody gets it: it went to
            // the desktop, locked or not.
            endSwitcher();
            if (auto ls_client = LockService::lockscreenClient()) {
                // Absolute, as for the greeter: its client takes it for that.
                shared::InputMessage lm = msg;
                if (lm.type_ == InputEventType::MouseMove) {
                    lm.value_a_ = static_cast<int32_t>(cursor_x);
                    lm.value_b_ = static_cast<int32_t>(cursor_y);
                }
                sendInput(*ls_client, lm);
            }
            return;   // next event
        }
    }

    // Esc ends what's being dragged, and it stays where it was. So does no button being down:
    // an app that was slow to notice the drag began it when the button was up already, and the
    // next click would have dropped it there.
    if (GetDnDState().active &&
        ((msg.type_ == InputEventType::KeyPress && msg.value_a_ == 1 /* KEY_ESC */ && msg.value_b_ != 0) ||
         (msg.type_ == InputEventType::MouseMove && !g_pointer_button_down) ||
         (msg.type_ == InputEventType::MouseButton && msg.value_a_ == 272 /* BTN_LEFT */ && msg.value_b_ != 0))) {
        cancelDrag();
        if (msg.type_ == InputEventType::KeyPress) {
            processPointerMotion(c);          // (the pointer's own shape again)
            return;   // next event
        }
    }

    // The pointer's held: the window hears how it moves, and it stays. Esc lets go, whatever
    // the app is doing (and is the app's as well: it may be on the full screen).
    if (const uint32_t holder = pointerHeldBy()) {
        if (msg.type_ == InputEventType::MouseMove) {
            shared::InputMessage by = msg;
            by.type_ = InputEventType::PointerMotion;
            sendInput(*g_surface_clients[holder], by);
            return;   // next event
        }
        if (msg.type_ == InputEventType::KeyPress && msg.value_a_ == 1 /* KEY_ESC */) holdPointer(holder, false);
    }

    // --- Mouse Move ---
    if (msg.type_ == InputEventType::MouseMove) {
        std::tie(cursor_x, cursor_y) = window_stack.keepPointer(cursor_x + static_cast<float>(msg.value_a_),
                                                                cursor_y + static_cast<float>(msg.value_b_));
        window_stack.updateDrag({cursor_x, cursor_y});

        // Active-resize drive + hover-cursor arbitration + hardware
        // cursor move (shared with the injected-input path).
        g_pointer_modifiers = msg.modifiers_;
        processPointerMotion(c);
    }

    // --- Mouse Button ---
    if (msg.type_ == InputEventType::MouseButton) {
        fbx::xkit::Offset mpos{cursor_x, cursor_y};
        if (!GetDnDState().active && tabCloseClick(msg, mpos)) return;
        if (!GetDnDState().active) tabShowClick(msg, mpos);
        if (msg.value_b_ == 1) { // press
            // Window-management chrome — resize edges, title bar and
            // its close/min/max buttons — responds to the LEFT button
            // only. Other buttons fall through to focus and are still
            // forwarded to the client (context menu, middle-click paste).
            const bool is_left = (msg.value_a_ == 272 /* BTN_LEFT */);
            // A click on one of the shell's popups goes to the shell,
            // even over an app window (no window chrome, no raise).
            const bool on_shell_popup = pointerTarget(mpos) == std::optional<uint32_t>(999u);
            // (Or on the second screen's taskbar: the press is its own, and no window's.)
            const bool on_second_bar = pointerTarget(mpos) == std::optional<uint32_t>(shared::kSecondBarSurfaceId);
            // (Or on one of the desktop's, lifted over the windows: #39.)
            const bool on_popup = on_shell_popup || on_second_bar || (window_stack.lifted(mpos) &&
                                                     pointerTarget(mpos) == std::optional<uint32_t>(shared::kDesktopSurfaceId));
            if (on_second_bar) {
                if (focused_surface != shared::kSecondBarSurfaceId && focused_surface != 999u) g_focus_before_grab = focused_surface;
                focused_surface = shared::kSecondBarSurfaceId;
            }
            if (on_shell_popup) focusShell();
            else snapPressedElsewhere();                // (snap layouts and snap assist go, #38)
            if (pointerTarget(mpos) != std::optional<uint32_t>(shared::kDesktopSurfaceId)) dropDesktopLifts();
            // Check for resize zone first (takes priority over drag/focus)
            const TitleButton button = titleButtonAt(mpos).second;
            auto resize_hit = on_popup || button != TitleButton::None ? decltype(window_stack.resizeHitTest(mpos)){}
                                             : window_stack.resizeHitTest(mpos);
            if (is_left && resize_hit) {
                auto [rsid, redges] = *resize_hit;
                focused_surface = rsid;
                window_stack.raiseToFocus(rsid);
                window_stack.startResize(rsid, mpos, redges);
            } else {
            auto title_hit = on_popup ? decltype(window_stack.hitTest(mpos)){}
                                            : window_stack.hitTest(mpos);
            // (A title bar under another window isn't what was clicked.)
            if (title_hit && window_stack.bodyHitTest(mpos) != title_hit) title_hit.reset();
            if (is_left && title_hit) {
                uint32_t win_id = *title_hit;
                focused_surface = win_id;
                window_stack.raiseToFocus(win_id);

                if (button == TitleButton::Close) {
                    closeWindow(win_id);
                } else if (button == TitleButton::Minimize) {
                    minimizeWindow(win_id);
                } else if (button == TitleButton::Maximize) {
                    window_stack.maximizeWindow(win_id);
                } else if (isDoubleClick(win_id, mpos)) {
                    window_stack.maximizeWindow(win_id);
                } else {
                    window_stack.startDrag(win_id, mpos);
                }
            } else {
                // Click in window body — focus without drag
                auto body_hit = on_popup ? std::optional<uint32_t>{}
                                         : window_stack.bodyHitTest(mpos);
                if (body_hit) {
                    focused_surface = *body_hit;
                    window_stack.raiseToFocus(*body_hit);
                } else if (!on_shell_popup && pointerTarget(mpos) == std::optional<uint32_t>(shared::kDesktopSurfaceId)) {
                    focused_surface = shared::kDesktopSurfaceId;   // the desktop's icons (#39)
                    if (!on_popup) SendDesktopPressed();           // (the on-screen keyboard goes)
                } else if (!on_shell_popup && !on_second_bar && g_surface_clients.contains(999u)) {
                    focusShell();   // the desktop or the taskbar, with no window there: the press is the shell's
                    SendDesktopPressed();
                }
            }
            } // end else (not resize_hit)
        } else if (msg.value_a_ == 272 /* BTN_LEFT */) { // left release
            // End resize/drag and deliver a drop only on the left
            // release — the button these interactions start on — so a
            // stray right/middle click mid-drag doesn't cancel or drop.
            window_stack.endResize();
            window_stack.endDrag();

            // ── DnD: deliver drop ──────────────────────────────────────
            auto& dnd = GetDnDState();
            if (dnd.active) {
                if (dnd.current_target != UINT32_MAX &&
                    g_surface_clients.contains(dnd.current_target)) {
                    const auto& wins = window_stack.getWindows();
                    auto wit = std::find_if(wins.begin(), wins.end(),
                        [&dnd](const Window& w){
                            return w.surface_id_ == dnd.current_target; });
                    const auto at = window_stack.windowOrigin(dnd.current_target);
                    const float rx = cursor_x - at.x_, ry = cursor_y - at.y_;
                    const UniqueFd file = DnDOpenDropped(dnd);
                    if (file && g_surface_clients[dnd.current_target]) OpenFilesService::given(*g_surface_clients[dnd.current_target], dnd.data);
                    DnDSendToClient(g_surface_clients[dnd.current_target],
                        shared::DnDOpcode::Drop,
                        rx, ry, dnd.mime_type, dnd.data.c_str(), file.get());
                    std::cout << "[DnD] Drop on surface " << dnd.current_target
                              << " data=" << dnd.data << "\n";
                    // A window dropped on is the one in use now, as if clicked: a password it
                    // asked for was typed into the window the file came from.
                    if (wit != wins.end()) {
                        const uint32_t onto = dnd.current_target;
                        focused_surface = onto;
                        window_stack.raiseToFocus(onto);
                    }
                }
                // Notify source that drag has ended
                DnDSendToClient(dnd.source_client,
                    shared::DnDOpcode::DragEnd,
                    0.0f, 0.0f, dnd.mime_type);
                ClearDnDState();
            }
        }
    }

    // --- TouchDown: focus the surface under the finger (slot 0 only) ---
    if (msg.type_ == InputEventType::TouchDown && msg.modifiers_ == 0) {
        fbx::xkit::Offset tpos{
            static_cast<float>(msg.value_a_),
            static_cast<float>(msg.value_b_)
        };
        auto title_hit = window_stack.hitTest(tpos);
        if (pointerTarget(tpos) != std::optional<uint32_t>(shared::kDesktopSurfaceId)) dropDesktopLifts();   // (#39)
        if (pointerTarget(tpos) == std::optional<uint32_t>(999u)) {
            focusShell();            // a tap on one of the shell's popups
        } else if (window_stack.lifted(tpos) && pointerTarget(tpos) == std::optional<uint32_t>(shared::kDesktopSurfaceId)) {
            focused_surface = shared::kDesktopSurfaceId;   // on one of the desktop's (#39)
        } else if (title_hit) {
            focused_surface = *title_hit;
            window_stack.raiseToFocus(*title_hit);
        } else {
            auto body_hit = window_stack.bodyHitTest(tpos);
            if (body_hit) {
                focused_surface = *body_hit;
                window_stack.raiseToFocus(*body_hit);
            } else if (pointerTarget(tpos) == std::optional<uint32_t>(shared::kDesktopSurfaceId)) {
                focused_surface = shared::kDesktopSurfaceId;
            } else if (g_surface_clients.contains(999u)) {
                focusShell();
            }
        }
    }

    // --- Hardware brightness keys ---
    if (msg.type_ == InputEventType::BrightnessUp ||
        msg.type_ == InputEventType::BrightnessDown) {
        int delta = (msg.type_ == InputEventType::BrightnessUp)
                    ? msg.value_a_ : -msg.value_a_;
        BacklightService::step(delta);
        return;   // next event
    }

    // --- Audio media keys ---
    if (msg.type_ == InputEventType::AudioVolumeUp  ||
        msg.type_ == InputEventType::AudioVolumeDown ||
        msg.type_ == InputEventType::AudioMute) {
        auto& audio = AudioService::getInstance();
        if (msg.type_ == InputEventType::AudioMute)
            audio.toggleMute();
        else {
            int delta = (msg.type_ == InputEventType::AudioVolumeUp)
                        ? msg.value_a_ : -msg.value_a_;
            audio.adjustVolume(delta);
        }
        return;   // next event
    }

    // --- Screenshot / screen-recording shortcuts ---
    if (msg.type_ == InputEventType::ScreenshotCapture ||
        msg.type_ == InputEventType::ScreenshotCaptureRegion) {
        ScreenshotService::getInstance().showBar(msg.type_ == InputEventType::ScreenshotCapture ? shared::CaptureWhat::Screen : shared::CaptureWhat::Area);
        return;   // next event
    }

    // --- Workspace switching ---
    if (msg.type_ == InputEventType::WorkspaceSwitch) {
        if (msg.value_a_ == -1) {
            // To the workspace beside this one (no key does yet).
            goToWorkspace(static_cast<uint32_t>(window_stack.desk() + msg.value_b_), 0);
        } else if (msg.value_a_ == -2) {
            window_stack.cycleLayoutMode();
        } else if (msg.value_a_ == -3) {
            // Super+[ / Super+]: shrink/grow the tiling master column.
            window_stack.adjustMasterRatio(msg.value_b_ > 0 ? 0.05f : -0.05f);
        } else if (msg.value_a_ == -4) {
            // Super+Shift+H/J/K/L: move focus to the nearest window
            // in that direction (no reorder — tiles stay put).
            using D = fbx::xserver::layout::Dir;
            D d = msg.value_b_ == 0 ? D::Left : msg.value_b_ == 1 ? D::Right
                : msg.value_b_ == 2 ? D::Up   : D::Down;
            uint32_t nf = window_stack.focusDirection(windowHolding(focused_surface), d);
            if (nf != focused_surface) focused_surface = nf;
        } else if (msg.value_a_ == -5) {
            // Super+M: promote the focused window to master.
            window_stack.swapWithMaster(windowHolding(focused_surface));
        } else if (msg.value_a_ == -6) {
            goToWorkspace(static_cast<uint32_t>(msg.value_b_), windowHolding(focused_surface));    // Super+Shift+1..9
        } else if (msg.value_a_ >= 0) {
            goToWorkspace(static_cast<uint32_t>(msg.value_a_), 0);   // Super+1..9
        }
    }

    // --- Move focused window to adjacent output: Super+Shift+Left/Right. With one screen
    // it goes to that side's upper corner. (It did both, with two.) ---
    if (msg.type_ == InputEventType::MoveWindowToOutput
            && focused_surface != 999u && focused_surface != shared::kDesktopSurfaceId) {
        const uint32_t moving = windowHolding(focused_surface);
        const auto& layout = window_stack.outputLayout();
        if (layout.size() < 2) window_stack.snapWindowQuarter(moving, msg.value_b_, -1);
        uint32_t cur_oi = window_stack.getWindowOutput(moving);
        const uint32_t new_oi = window_stack.outputBeside(cur_oi, msg.value_b_ < 0 ? -1 : 1);

        if (new_oi != cur_oi) {
            window_stack.moveWindowToOutput(moving, new_oi);
            // Notify the moved app about its new display environment
            if (g_surface_clients.contains(moving)) {
                shared::XBusMessage disp_msg{};
                std::strncpy(disp_msg.service_name_, "com.freebsdx.Display",
                             sizeof(disp_msg.service_name_) - 1);
                disp_msg.opcode_ = static_cast<uint32_t>(
                    shared::DisplayOpcode::OutputChanged);
                shared::DisplayWindowInfo wi{};
                wi.output_idx_    = new_oi;
                wi.output_width_  = static_cast<uint32_t>(layout[new_oi].width_);
                wi.output_height_ = static_cast<uint32_t>(layout[new_oi].height_);
                wi.x_offset_      = layout[new_oi].x_offset_;
                std::memcpy(disp_msg.payload_, &wi, sizeof(wi));
                (void)g_surface_clients[moving]->sendSurely(
                    {reinterpret_cast<const uint8_t*>(&disp_msg),
                     sizeof(disp_msg)});
            }
            std::cout << "[wm] Window " << moving
                      << " moved to output " << new_oi
                      << " via Super+Shift+"
                      << (msg.value_b_ < 0 ? "Left" : "Right") << "\n";
        }
    }

    // --- Alt+Tab: through the windows, the one used last first; what it's at when Alt is
    // let go comes to the front ---
    if (msg.type_ == InputEventType::CycleFocus) {
        const auto open = window_stack.openWindows();
        if (const uint32_t at = g_switcher.step(msg.value_b_, idsOf(open), !open.empty() && !open.front()->is_minimized_)) {
            RebuildAndBroadcastWindowList(&window_stack);      // (what it's of, first)
            SendSwitcherAt(at);
        }
    }
    if (msg.type_ == InputEventType::SwitcherDismiss && g_switcher.on()) {
        if (const uint32_t id = g_switcher.end(idsOf(window_stack.openWindows()))) {
            window_stack.raiseToFocus(id);
            focused_surface = id;
            g_scene_dirty = true;
        }
        SendSwitcherEnd();
    }
    // (Esc: stay here.)
    if (g_switcher.on() && msg.type_ == InputEventType::KeyPress && msg.value_a_ == 1) {
        if (msg.value_b_ != 0) endSwitcher();
        return;
    }

    // --- Three- or four-finger swipes (swipe_gesture.h): left/right through the apps,
    // down the desktop, up (or down again) the windows back ---
    if (msg.type_ == InputEventType::GestureSwipeBegin) {
        g_swipe.begin(msg.value_a_);
    } else if (msg.type_ == InputEventType::GestureSwipeUpdate && g_swipe.on()) {
        if (const int by = g_swipe.update(msg.value_a_, msg.value_b_)) {
            const auto open = window_stack.openWindows();
            if (const uint32_t at = g_switcher.step(by, idsOf(open), !open.empty() && !open.front()->is_minimized_)) {
                RebuildAndBroadcastWindowList(&window_stack);
                SendSwitcherAt(at);
            }
        }
    } else if (msg.type_ == InputEventType::GestureSwipeEnd) {
        switch (g_swipe.end(msg.value_a_ != 0)) {
        case SwipeGesture::Ends::Switched:
            if (const uint32_t id = g_switcher.end(idsOf(window_stack.openWindows()))) {
                window_stack.raiseToFocus(id);
                focused_surface = id;
                desktopShown().forget();
                g_scene_dirty = true;
                std::cout << "[wm] Swipe: switched to " << id << "\n";
            }
            SendSwitcherEnd();
            break;
        case SwipeGesture::Ends::Down:
            if (AllWindowsShown()) {                       // (all the windows up: away)
                SendAllWindows(false);
                std::cout << "[wm] Swipe down: all the windows put away\n";
            } else if (!desktopStillShown()) {
                showDesktop();
            } else {
                putWindowsBack();                          // (down again: back, as Super+D does it twice)
            }
            break;
        case SwipeGesture::Ends::Up:
            if (desktopShown().on()) {
                putWindowsBack();
            } else if (!AllWindowsShown() && !window_stack.openWindows().empty()) {
                SendAllWindows(true);
                std::cout << "[wm] Swipe up: all the windows\n";
            }
            break;
        case SwipeGesture::Ends::Nothing:
            endSwitcher();   // (cancelled, or back where it started: as it was)
            break;
        }
    }

    // --- Snap layouts (#38): Super+Z, for the window in use ---
    if (msg.type_ == InputEventType::SnapLayoutsToggle) {
        snapLayoutsByKeys();
        return;
    }

    // --- Snap: maximize / half / quarter / restore ---
    if (msg.type_ == InputEventType::SnapWindow && focused_surface != 999u && focused_surface != shared::kDesktopSurfaceId) {
        switch (msg.value_a_) {
        case 0: window_stack.maximizeWindow(windowHolding(focused_surface));          break;
        case 1: window_stack.snapWindow(windowHolding(focused_surface), -1);          break; // left half
        case 2: window_stack.restoreWindow(windowHolding(focused_surface));           break;
        case 3: window_stack.snapWindow(windowHolding(focused_surface), +1);          break; // right half
        case 4: window_stack.snapWindowQuarter(windowHolding(focused_surface),-1,-1); break; // top-left
        case 5: window_stack.snapWindowQuarter(windowHolding(focused_surface),+1,-1); break; // top-right
        case 6: window_stack.snapWindowQuarter(windowHolding(focused_surface),-1,+1); break; // bottom-left
        case 7: window_stack.snapWindowQuarter(windowHolding(focused_surface),+1,+1); break; // bottom-right
        default: break;
        }
    }

    // --- Shell actions: forward to the shell ---
    // (Clipboard history, colour picker, quick note and shortcut help were
    // forwarded nowhere — Super+V/P/N/'/' did nothing.)
    if (msg.type_ == InputEventType::DashboardToggle ||
        msg.type_ == InputEventType::SearchToggle ||
        msg.type_ == InputEventType::LauncherToggle ||
        msg.type_ == InputEventType::ClipboardHistoryToggle ||
        msg.type_ == InputEventType::ColorPickerToggle ||
        msg.type_ == InputEventType::QuickNoteToggle ||
        msg.type_ == InputEventType::EmojiToggle ||
        msg.type_ == InputEventType::WidgetsToggle ||
        msg.type_ == InputEventType::OpenApp ||
        msg.type_ == InputEventType::SecureMenu ||
        msg.type_ == InputEventType::ShortcutHelpToggle) {
        if (g_surface_clients.contains(999u)) {
            (void)g_surface_clients[999u]->sendSurely(
                {reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
        }
    }

    // --- Super+F3: toggle compositor GPU debug overlay ---
    if (msg.type_ == InputEventType::DebugOverlayToggle) {
        comp->toggleDebugOverlay();
        std::cout << "[xserver] Debug overlay: "
                  << (comp->isDebugOverlayVisible() ? "ON" : "OFF") << "\n";
    }

    // --- XF86 playback media keys → MediaPlayerService broadcast ---
    if (msg.type_ == InputEventType::MediaPlay ||
        msg.type_ == InputEventType::MediaStop ||
        msg.type_ == InputEventType::MediaNext ||
        msg.type_ == InputEventType::MediaPrev) {
        uint32_t key = (msg.type_ == InputEventType::MediaPlay) ? 0u :
                       (msg.type_ == InputEventType::MediaStop) ? 1u :
                       (msg.type_ == InputEventType::MediaNext) ? 2u : 3u;
        MediaPlayerService::broadcastMediaKey(key);
    }

    // A desktop shortcut's key is the desktop's: pressed or let go, no app is told of it.
    // (Super+V typed a "v" into the window in front, Super+Enter sent its form, Alt+Tab
    // was a Tab in the Terminal.)
    static std::unordered_set<int32_t> ours_down;
    const bool a_key = msg.type_ == InputEventType::KeyPress, press = a_key && msg.value_b_ != 0;
    const auto shortcut = press ? shortcuts::meaningOf(static_cast<uint32_t>(msg.value_a_), msg.modifiers_) : shortcuts::Meaning{};
    bool ours = false;
    if (shortcut) ours = true, ours_down.insert(msg.value_a_);
    else if (a_key) ours = ours_down.erase(msg.value_a_) != 0 && !press;

    // --- Super+Enter: launch terminal ---
    if (shortcut.id == shortcuts::kTerminal
        && access((peer::ownDirectory() + "terminal").c_str(), X_OK) == 0) {
        // posix_spawn, not fork+setenv: the compositor is
        // multithreaded, and the child may only run
        // async-signal-safe code before exec.
        std::vector<std::string> env;
        for (char** e = environ; e && *e; ++e) {
            std::string_view kv(*e);
            if (kv.starts_with("LD_LIBRARY_PATH=") || kv.starts_with("XBUS_SOCKET=")) continue;
            env.emplace_back(kv);
        }
        env.push_back(std::string("XBUS_SOCKET=") + kSocketPath);
        std::vector<char*> envp;
        for (auto& kv : env) envp.push_back(kv.data());
        envp.push_back(nullptr);
        char arg0[] = "terminal";
        char* argv[] = {arg0, nullptr};
        pid_t pid = -1;
        const std::string term = peer::ownDirectory() + "terminal";
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);   // (nothing of the compositor's: its sound device, …)
        if (posix_spawn(&pid, term.c_str(), &fa, nullptr, argv, envp.data()) != 0)
            std::cerr << "[xserver] Super+Enter: can't start the terminal\n";
        posix_spawn_file_actions_destroy(&fa);
    }

    // --- Super+Q: close the focused app window (reliable keyboard
    // fallback for the small title-bar close button). Never closes
    // the shell (999). Mirrors the title-bar close path. ---
    if (shortcut.id == shortcuts::kClose) {
        closeWindow(windowHolding(focused_surface));
        RebuildAndBroadcastWindowList(&window_stack);
    }

    // --- Super+D: the desktop, or (again) the windows back as they were. ---
    if (shortcut.id == shortcuts::kDesktop) {
        if (AllWindowsShown()) SendAllWindows(false);
        if (desktopStillShown()) putWindowsBack("Super+D");
        else showDesktop("Super+D");
    }

    // --- Super+L: lock the screen (spawns the lock screen via
    // LockService, same path as the Quick Settings Lock button). ---
    if (shortcut.id == shortcuts::kLock) {
        LockService::lock("Super+L");
    }

    // --- Super+H: the Assistant, listening (the shell starts it, or brings it to
    // the front, with "listen"). ---
    if (shortcut.id == shortcuts::kAssistant) {
        std::cout << "[xserver] Super+H: the Assistant, listening\n";
        assistantListen();
    }

    if (ours || tabKey(msg)) return;

    // --- Forward keyboard, mouse, touch, stylus, and pinch to apps ---
    // Suppress mouse move/button while a DnD drag is active.
    const bool dnd_active = GetDnDState().active;

    // Track the implicit pointer grab: a held button keeps motion
    // on the surface that received the press.
    noteButton(msg);

    if (!dnd_active && msg.type_ == InputEventType::MouseMove) {
        // Pointer focus: motion follows the surface under the cursor,
        // unless a button is held (implicit grab → keep it on the
        // focused surface). Falls back to the shell (999) over the
        // desktop. Coordinates are rewritten to surface-local
        // absolute so any surface can hit-test correctly regardless
        // of when it started receiving motion.
        uint32_t target = g_pointer_button_down
            ? focused_surface
            : pointerTarget({cursor_x, cursor_y}).value_or(999u);
        // (Moved or sized by a frame its program draws: takePointerFor.)
        if (g_pointer_over == 0 && (window_stack.isDragging() || window_stack.isResizing())) return;
        if (target != g_pointer_over) {
            tellPointerOver(g_pointer_over, 0);
            tellPointerOver(target, target);
            // The window it left is told it's gone (a move to -1,-1): what it shows while
            // pointed at goes, a button's hover as well. (The bridge was told above.)
            if (const auto it = g_surface_clients.find(g_pointer_over);
                it != g_surface_clients.end() && it->second && !peer::isOneOf(it->second->fd(), {"xwayland-bridge"})) {
                shared::InputMessage gone{};
                gone.type_ = InputEventType::MouseMove;
                gone.value_a_ = gone.value_b_ = -1;
                sendInput(*it->second, gone);
            }
            g_pointer_over = target;
        }
        if (g_surface_clients.contains(target)) {
            shared::InputMessage local = msg;
            auto o = window_stack.windowOrigin(target);
            local.value_a_ = static_cast<int32_t>(cursor_x - o.x_);
            local.value_b_ = static_cast<int32_t>(cursor_y - o.y_);
            sendInput(*g_surface_clients[target], local);
        }
    } else if (msg.type_ == InputEventType::MouseWheel) {
        // Scroll targets the surface under the pointer, not the
        // keyboard-focused one (scroll never updates focus, so there
        // is nothing to correct it otherwise).
        uint32_t target =
            pointerTarget({cursor_x, cursor_y}).value_or(999u);
        if (g_surface_clients.contains(target)) {
            sendInput(*g_surface_clients[target], msg);
        }
    } else if (msg.type_ == InputEventType::KeyPress          ||
        msg.type_ == InputEventType::TouchDown         ||
        msg.type_ == InputEventType::TouchMove         ||
        msg.type_ == InputEventType::TouchUp           ||
        msg.type_ == InputEventType::StylusDown        ||
        msg.type_ == InputEventType::StylusMove        ||
        msg.type_ == InputEventType::StylusUp          ||
        msg.type_ == InputEventType::StylusProximity   ||
        msg.type_ == InputEventType::GesturePinchBegin ||
        msg.type_ == InputEventType::GesturePinchUpdate||
        msg.type_ == InputEventType::GesturePinchEnd   ||
        (!dnd_active && msg.type_ == InputEventType::MouseButton)) {
        // A key let go is told to the window that was told of its going down, also when
        // another window has the keyboard by now: or a game would think it held for ever.
        static std::unordered_map<int32_t, uint32_t> keys_down;   // key → the window told
        if (msg.type_ == InputEventType::KeyPress && msg.value_b_ == 0) {
            if (const auto held = keys_down.find(msg.value_a_); held != keys_down.end()) {
                const uint32_t told = held->second;
                keys_down.erase(held);
                if (told != focused_surface) {
                    if (g_surface_clients.contains(told))
                        sendInput(*g_surface_clients[told], msg);
                    return;
                }
            }
        }
        if (g_surface_clients.contains(focused_surface)) {
            tellKeyboardOver();
            auto& focused_client = g_surface_clients[focused_surface];
            // A press in the window ends the syllable being typed there. (A finger on the
            // on-screen keyboard over it doesn't: that's typing it.)
            const bool finger = msg.type_ == InputEventType::TouchDown || msg.type_ == InputEventType::StylusDown;
            if (finger ? pointerTarget({static_cast<float>(msg.value_a_), static_cast<float>(msg.value_b_)}) == focused_surface
                       : msg.type_ == InputEventType::MouseButton && msg.value_b_ != 0)
                ImeService::finishTyping(focused_client);
            // IME intercepts KeyPress events — if consumed, do not forward.
            if (msg.type_ == InputEventType::KeyPress &&
                ImeService::FilterKeyPress(focused_client, msg)) {
                // consumed by IME
            } else {
                shared::InputMessage out = msg;
                // (Super with a key nobody uses isn't typing.)
                if (a_key && (msg.modifiers_ & 8u)) out.char_value_ = 0;
                // Touch/stylus carry screen-absolute coordinates; rewrite
                // them to surface-local (as MouseMove already is) so the
                // client hit-tests correctly for off-origin windows.
                switch (msg.type_) {
                    case InputEventType::TouchDown:
                    case InputEventType::TouchMove:
                    case InputEventType::TouchUp:
                    case InputEventType::StylusDown:
                    case InputEventType::StylusMove:
                    case InputEventType::StylusUp:
                    case InputEventType::StylusProximity: {
                        auto o = window_stack.windowOrigin(focused_surface);
                        out.value_a_ = msg.value_a_ - static_cast<int32_t>(o.x_);
                        out.value_b_ = msg.value_b_ - static_cast<int32_t>(o.y_);
                        break;
                    }
                    default: break;
                }
                if (msg.type_ == InputEventType::KeyPress && msg.value_b_ != 0) {
                    // (Held on into another window, its repeats are that window's: the first
                    // of them lets it go in the window it was pressed in.)
                    const auto held = keys_down.find(msg.value_a_);
                    if (held != keys_down.end() && held->second != focused_surface && g_surface_clients.contains(held->second)) {
                        shared::InputMessage up = msg;
                        up.value_b_ = 0;
                        sendInput(*g_surface_clients[held->second], up);
                    }
                    keys_down[msg.value_a_] = focused_surface;
                }
                sendInput(*focused_client, out);
            }
        }
    }
}

// The second taskbar's Start button (ShellOpcode::OpenStart): as the Super key, to the shell.
static void openStart() {
    std::cout << "[xserver] Start, from the second screen's taskbar\n";
    if (!g_surface_clients.contains(999u)) return;
    shared::InputMessage m{};
    m.type_ = InputEventType::LauncherToggle;
    (void)g_surface_clients[999u]->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
    focusShell();   // (typed letters search in Start)
}
[[maybe_unused]] const bool g_start_hooked = (fbx::xserver::g_open_start = &openStart, true);

}  // namespace fbx::xserver::compositor
