// The compositor: the frame loop (compositing and showing frames). Moved out of main() (review #8);
// compositor_loop.h says how the parts fit together.

#include "xserver/compositor_loop.h"
#include "xserver/compositor_state.h"
#include <cstdio>
#include <cstdlib>
#include "xserver/fs_noexcept.h"
#include "xserver/key_repeat.h"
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
#include "xkit/translator.h"
#include "xserver/scrolldir_service.h"
#include "xserver/touchpad_service.h"
#include "xserver/pointer_service.h"
#include "xserver/refresh_rate_service.h"
#include "xserver/color_filter_service.h"
#include "xserver/nightlight_service.h"
#include <array>
#include <set>
#include "xserver/micmute_service.h"
#include "xserver/wakelock_service.h"
#include "xserver/gps_service.h"
#include "xserver/window_stack.h"
#include "xserver/window_decorator.h"
#include "xserver/vulkan_compositor.h"
#include "shared/gpu_order.h"
#include "shared/event_log.h"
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
using namespace fbx::xserver::compositor;

namespace fbx::xserver::compositor {

// The second screen's taskbar is told its width when that screen's changes (another
// monitor, another mode, arranged): it lays itself out again, as the shell does.
static void tellSecondBar() {
    static float told_w = 0.0f;
    const auto client = g_surface_clients.find(shared::kSecondBarSurfaceId);
    if (client == g_surface_clients.end() || !client->second) { told_w = 0.0f; return; }
    const auto bar = window_stack.secondBar();
    if (!bar) return;                                   // (out of sight: keeps its size)
    // Told once at least: one started before the monitor was plugged in was made as wide
    // as the laptop's screen, and was stretched across the monitor.
    if (told_w != 0.0f && std::abs(bar->w - told_w) < 0.5f) return;
    told_w = bar->w;
    std::cout << "[xserver] the second screen's taskbar: " << std::lround(bar->w) << " wide\n";
    RenderMessage cfg{};
    cfg.surface_id_ = shared::kSecondBarSurfaceId;
    cfg.status_ = RenderMessageStatus::ConfigureRequest;
    cfg.width_ = static_cast<uint32_t>(std::lround(bar->w));
    cfg.height_ = static_cast<uint32_t>(kDockHeight);
    cfg.geom_x_ = static_cast<int32_t>(shared::kScales);
    cfg.damage_x_ = window_stack.getOutputScale(0);     // (windows are drawn at output 0's)
    (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
    g_scene_dirty = true;
}

// Show what the compositor drew, on each output.
void showFrames(CompositorContext& c, size_t num_outputs, bool& nothing_new) {
    [[maybe_unused]] auto& comp = c.comp;
    [[maybe_unused]] auto& drm_ptr = c.drm_ptr;
    noteShown();
    // Export and flip each output to the DRM kernel
    for (size_t i = 0; i < num_outputs; ++i) {
        if (drm_ptr && drm_ptr->copyScanout()) {
            const auto& drawn = comp->drawnRects(i);
            if (drawn.empty()) { if (i == 0) nothing_new = true; continue; }
            auto frame = comp->frameData(i);
            if (!frame) { LOG_ERROR("Output {}: no frame to copy", i); continue; }
            auto r = drm_ptr->presentPixels(i, frame->pixels, frame->stride,
                                            g_flips.flag(i), &drawn);
            if (!r) {
                g_show_whole = g_scene_dirty = true;
                LOG_ERROR("Output {}: showing a copied frame failed: {}", i, r.error().message());
            } else {
                g_flips.sent(i);
                if (i == 0) SystemService::incrementFrameCount();
            }
            continue;
        }
        // Nothing changed: the frame on the screen is still right.
        if (comp->drawnRects(i).empty()) { if (i == 0) nothing_new = true; continue; }
        auto export_res = comp->exportTarget(i);
        if (!export_res) continue;

        uint32_t fb_id = 0;
        uint32_t buf_idx = (comp->getCurrentFrame(i) - 1) % 2;
        uint32_t cache_key = static_cast<uint32_t>(i) * 1000000u + buf_idx;

        if (g_fb_cache.contains(cache_key)) {
            fb_id = g_fb_cache[cache_key];
        } else if (drm_ptr && i < drm_ptr->outputs().size()) {
            const auto& out = drm_ptr->outputs()[i];
            auto fb_res = drm_ptr->importFdAndAddFb(
                export_res.value(), out.mode.width_, out.mode.height_,
                comp->getDrmFormat(i), comp->getStride(i), comp->getModifier(i));
            if (fb_res) {
                fb_id = fb_res.value();
                g_fb_cache[cache_key] = fb_id;
            } else {
                LOG_ERROR("Output {}: failed to import compositor buffer: {}", i, fb_res.error().message());
            }
        }

        if (fb_id != 0 && drm_ptr) {
            auto flip_res = drm_ptr->flipOutput(i, fb_id, g_flips.flag(i));
            if (flip_res) {
                g_flips.sent(i);
                if (i == 0) SystemService::incrementFrameCount();
            } else {
                // Only what changed was drawn, into the picture that's not on the screen: that
                // one wasn't shown, and the next is drawn on the other. All of it, then (old
                // pieces of windows stayed on a television after refused flips).
                g_show_whole = g_scene_dirty = true;
                LOG_ERROR("Output {}: DRM page flip failed: {}", i, flip_res.error().message());
            }
        }
        close(export_res.value());
    }
}

void gpuStopped() {
    fbx::event::error("The GPU stopped: the desktop starts again, in software");
    g_exit_code = kSoftwareExitCode;
    g_loop->stop();
}

// The display has something to say: mostly that it shows the last frame now. A tick that
// had to wait for that is made up for at once: at the next one, a frame that takes most of
// a refresh to draw would miss the one after, and only every other refresh get a new frame.
void displayEvent(CompositorContext& c) {
    if (!c.drm_ptr) return;
    c.drm_ptr->handleEvent();
    if (g_flips.any() || !c.tick_waits) return;
    renderTick(c);
}

// The full-screen window in use is over the taskbar, until the shell has something to show
// (a question, the volume, the search) or another window is used; its app is told when
// it's full screen and when not (Super+Down ends it too); and a pointer left alone over it
// goes out of the way.
// The desktop's popups (#39) go when something else is pressed or takes the keyboard:
// drawn over the windows, one left open would stay over the window now used. Its lifts
// end now, and the desktop is told (an empty DesktopLift), to close them.
void dropDesktopLifts() {
    if (window_stack.lifts().empty()) return;
    window_stack.dropLifts();
    g_scene_dirty = true;
    const auto client = g_surface_clients.find(shared::kDesktopSurfaceId);
    if (client == g_surface_clients.end()) return;
    shared::XBusMessage m{};
    m.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::DesktopLift);
    std::strncpy(m.service_name_, "com.freebsdx.Shell", sizeof(m.service_name_) - 1);
    (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
static void followDesktopFocus() {
    static uint32_t last = 0;
    if (std::exchange(last, focused_surface) != focused_surface && focused_surface != shared::kDesktopSurfaceId)
        dropDesktopLifts();
}

// The workspace in view, told once it's another: by a key, or by raising a window that's there.
static void followWorkspace() {
    static uint8_t told = 0;
    if (std::exchange(told, window_stack.desk()) == window_stack.desk()) return;
    BroadcastWorkspaceChanged(window_stack.desk());
    RebuildAndBroadcastWindowList(&window_stack);
    g_scene_dirty = true;
}

static void followFullscreen(DrmDevice* drm) {
    using clock = std::chrono::steady_clock;
    const bool shell_shows = shellPopupOpen();
    // (Only an app's window covers: not the shell's surfaces, nor the desktop's icons.)
    const bool app = focused_surface != 999u && focused_surface != 998u && focused_surface != shared::kDesktopSurfaceId;
    if (window_stack.setCover(shell_shows || LockService::isLocked() || !app ? 0u : windowHolding(focused_surface))) g_scene_dirty = true;

    static std::set<uint32_t> told;
    std::set<uint32_t> now;
    for (const auto& w : window_stack.getWindows())
        if (w.is_fullscreen_) now.insert(w.surface_id_);
    if (now != told) {
        const auto tell = [](uint32_t id, bool on) {
            const auto client = g_surface_clients.find(id);
            if (client == g_surface_clients.end()) return;
            shared::FullscreenRequest r{id, on ? 1u : 0u};
            shared::XBusMessage m{};
            m.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::FullscreenChanged);
            std::strncpy(m.service_name_, "com.freebsdx.Shell", sizeof(m.service_name_) - 1);
            std::memcpy(m.payload_, &r, sizeof(r));
            (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        };
        for (const uint32_t id : now) if (!told.contains(id)) tell(id, true);
        for (const uint32_t id : told) if (!now.contains(id)) tell(id, false);
        told = std::move(now);
    }

    static float x = -1, y = -1;
    static clock::time_point moved{};
    static bool hidden = false;
    if (cursor_x != x || cursor_y != y) { x = cursor_x; y = cursor_y; moved = clock::now(); }
    const bool hide = pointerHeldBy() != 0 || (window_stack.cover() != 0 && clock::now() - moved > std::chrono::seconds(3));
    if (hide == hidden || !drm) return;
    hidden = hide;
    if (hide) drm->hideCursorAll();
    else if (!LockService::isLocked())
        for (size_t i = 0; i < window_stack.outputLayout().size(); ++i) drm->showCursor(i);
}


void typeHeldKeys(CompositorContext& c) {
    if (!g_seat_active) return;
    if (c.input) c.input->setKeyFilters(g_key_filters);          // (accessibility's: as set now)
    static HeldForSure sure;
    const auto now = fbx::xserver::KeyRepeat::Clock::now();
    if (!sure.ask(now)) return;
    if (auto again = g_key_repeat.due(now)) handleInput(c, *again);
    if (c.input) for (auto& m : c.input->dueKeys()) handleInput(c, m);
}

void renderTick(CompositorContext& c) {
    c.tick_waits = false;
    [[maybe_unused]] auto& comp = c.comp;
    [[maybe_unused]] auto& drm_ptr = c.drm_ptr;
    [[maybe_unused]] auto& loop = c.loop;
    [[maybe_unused]] auto& seat = c.seat;
    [[maybe_unused]] auto& input = c.input;
    [[maybe_unused]] const uint32_t screen_w = c.screen_w;
    [[maybe_unused]] const uint32_t screen_h = c.screen_h;
    [[maybe_unused]] const bool headless = c.headless;
    [[maybe_unused]] float& last_cursor_x = c.last_cursor_x;
    [[maybe_unused]] float& last_cursor_y = c.last_cursor_y;
    if (comp && comp->titleFontsCame()) g_scene_dirty = true;   // (titles, for windows there before their font)
    // Screen reader: say which window has focus ("Settings, window") when it
    // changes — also once its title arrives, since a new window is focused
    // before its app sets the title.
    {
        static uint32_t    spoken_surface = 0;
        static std::string spoken_title;
        if (focused_surface != 999u && focused_surface != 998u) {
            std::string title = window_stack.windowTitle(windowHolding(focused_surface));
            if (!title.empty() && (focused_surface != spoken_surface || title != spoken_title)) {
                spoken_surface = focused_surface;
                spoken_title = title;
                AccessibilityService::BroadcastAnnounce(focused_surface, xkit::trf("{0}, window", {title}));
            }
        }
    }
    RebuildAndBroadcastWindowList(&window_stack);   // (if anything about them changed)
    tellWhoIsSeen(g_seat_active && !LockService::isLocked() && IdleService::phase() != idle::Phase::Off);
    tellWhoIsInFront(g_seat_active && !LockService::isLocked() && IdleService::phase() != idle::Phase::Off);
    tellFullScreens(IdleService::phase() == idle::Phase::Off);
    if (!g_seat_active) return;   // seat handed to another VT — don't touch the GPU
    if (comp->frameBusy()) return;   // the last one's still being drawn
    if (g_flips.any()) {
        // Watchdog: a healthy flip completes in ~1 frame (16ms @60Hz). If one
        // hasn't in 200ms, its completion event was dropped (a lost flip would
        // otherwise wedge the display black forever) — force-clear and re-render.
        if (g_flips.waited() < std::chrono::milliseconds(200)) {
            c.tick_waits = true;
            return;
        }
        drainDrmEvents(drm_ptr, 0);       // a busy loop, not a lost event?
        if (g_flips.any()) {
            LOG_WARN("[flip] page-flip completion not seen in 200ms — recovering (dropped event?)");
            g_flips.forget();
        }
    }

    float dx = 0, dy = 0, dw = 0, dh = 0;
    if (cursor_x != last_cursor_x || cursor_y != last_cursor_y) {
        dx = std::min(cursor_x, last_cursor_x) - 10;
        dy = std::min(cursor_y, last_cursor_y) - 10;
        dw = std::abs(cursor_x - last_cursor_x) + 40;
        dh = std::abs(cursor_y - last_cursor_y) + 40;
        last_cursor_x = cursor_x; last_cursor_y = cursor_y;
        if (comp->magnifying()) g_scene_dirty = true;   // the magnified view follows the pointer
    }

    followFullscreen(drm_ptr);
    followDesktopFocus();
    followWorkspace();
    snapTick(c);                                    // snap layouts and snap assist (#38)
    // Windows maximized, snapped, dragged larger…: their apps draw at the new size.
    for (const auto& told : window_stack.takeSizesToTell(std::chrono::steady_clock::now())) {
        const auto client = g_surface_clients.find(told.surface_id);
        if (client == g_surface_clients.end()) continue;
        RenderMessage cfg{};
        cfg.surface_id_ = told.surface_id;
        cfg.status_ = RenderMessageStatus::ConfigureRequest;
        cfg.width_ = told.width;
        cfg.height_ = told.height;
        cfg.stride_ = told.is;
        (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
    }
    for (const auto& p : window_stack.takePlacesToTell()) {   // (for where their menus have room)
        const auto client = g_surface_clients.find(p.surface_id);
        if (client == g_surface_clients.end()) continue;
        RenderMessage at{};
        at.surface_id_ = p.surface_id;
        at.status_ = RenderMessageStatus::WindowAt;
        at.damage_x_ = static_cast<float>(p.at[0]);
        at.damage_y_ = static_cast<float>(p.at[1]);
        at.geom_x_ = p.at[2]; at.geom_y_ = p.at[3]; at.geom_w_ = p.at[4]; at.geom_h_ = p.at[5];
        (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&at), sizeof(at)});
    }
    tellKeyboardOver();
    {   // FBX_MOTION_SLOW=N (headless only): N times slower, so a picture can be taken mid-way.
        static const float slow = [] {
            const char* v = std::getenv("FBX_MOTION_SLOW");
            const float n = compositor::g_headless && v ? std::strtof(v, nullptr) : 1.0f;
            return n >= 1.0f && n <= 100.0f ? n : 1.0f;
        }();
        MotionEngine::step(0.016f / slow, window_stack, g_reduce_motion);
    }
    {   // Closed windows still fading: their pictures stay till then.
        std::vector<VkImage> fading;
        for (const auto& w : window_stack.fading()) fading.push_back(w.surface_image_);
        comp->hold(fading);
    }
    for (const auto& w : window_stack.getWindows()) {
        if (std::abs(w.position_.x_ - w.target_position_.x_) > 0.1f ||
            std::abs(w.position_.y_ - w.target_position_.y_) > 0.1f) {
            dx = 0; dy = 0; dw = screen_w; dh = screen_h;
            break;
        }
    }

    // Use DRM's authoritative output count when hardware is present;
    // fall back to compositor's own count in headless/virtual mode.
    size_t num_outputs = (drm_ptr && !drm_ptr->outputs().empty())
        ? drm_ptr->outputs().size()
        : std::max<size_t>(1, comp->outputCount());
    // Composite + flip only when the scene changed or an animation is in
    // flight; otherwise hold the last scanned-out frame. Continuously
    // re-flipping an unchanging scene blinked the whole display on the login
    // greeter (the composited content is provably identical frame-to-frame).
    // idle_skip forces a redraw at least every ~0.5s so a missed dirty
    // signal can never wedge the screen.
    bool animating = std::abs(window_stack.scene_offset_ -
                              window_stack.target_scene_offset_) > 0.1f || !window_stack.fading().empty();
    if (!animating) {
        for (const auto& w : window_stack.getWindows()) {
            if (std::abs(w.position_.x_ - w.target_position_.x_) > 0.1f ||
                std::abs(w.position_.y_ - w.target_position_.y_) > 0.1f ||
                std::abs(w.size_.width_  - w.target_size_.width_)  > 0.1f ||
                std::abs(w.size_.height_ - w.target_size_.height_) > 0.1f ||
                std::abs(w.scale_        - w.target_scale_)        > 0.001f ||
                std::abs(w.opacity_      - w.target_opacity_)      > 0.001f) {
                animating = true;
                break;
            }
        }
    }
    tellSecondBar();
    static int idle_skip = 0;
    // Locked or unlocked since the last frame: drawn now, not at the next safety redraw
    // (the desktop stayed up for half a second).
    if (g_redraw_asked.exchange(false)) g_scene_dirty = true;
    // A headset's voice-recognition button (bluetooth_audio): as Super+H, unless locked.
    if (g_assistant_asked.exchange(false)) {
        if (LockService::isLocked()) std::cout << "[xserver] a headset's button: locked, the Assistant not opened\n";
        else { std::cout << "[xserver] a headset's button: the Assistant, listening\n"; assistantListen(); }
    }
    static bool drawn_locked = false;
    if (LockService::isLocked() != drawn_locked) {
        drawn_locked = !drawn_locked;
        g_scene_dirty = true;
    }
    // (Dark: drawn once, when it goes dark.)
    const bool dark = IdleService::phase() == idle::Phase::Off;
    static bool dark_drawn = false;
    if (!dark) dark_drawn = false;
    bool must_render = dark ? !dark_drawn : g_scene_dirty || animating || (++idle_skip >= 30);
    // Dark, its black frame shown (its flip done: we're past the wait above): the
    // displays off, once.
    if (dark && dark_drawn && !must_render && !g_dpms_off && drm_ptr && !HeadlessService::isHeadless()) {
        g_dpms_off = true;   // (even if a connector refused: not retried every frame)
        drm_ptr->displaysOff();
    }
    if (must_render && dark) dark_drawn = true;
    // Wrapped (not early-return) so the input drains further below always run.
    if (must_render) {
    idle_skip = 0;
    g_scene_dirty = false;

    comp->setFocusedSurface(windowHolding(focused_surface));
    (void)updateHoveredButton(c);
    comp->setLocked(LockService::isLocked());
    g_composing_secure = LockService::isLocked() || dark;
    // (Not also every few seconds, just in case: a still screen is then never
    // flipped, and the display can stay in self refresh and deep sleep.)
    if (g_show_whole) {
        comp->damageAll();
        g_show_whole = false;
    }
    bool nothing_new = false;   // the first output: nothing changed, so nothing to show
    for (size_t i = 0; i < num_outputs; ++i) {
        auto drawn = comp->composite(i, window_stack, cursor_x, cursor_y, dx, dy, dw, dh);
        if (!drawn && drawn.error() == VulkanError::DeviceLost) {
            gpuStopped();
            return;
        }
    }
    if (comp->frameBusy() && !comp->submitFrame()) {
        gpuStopped();
        return;
    }
    window_stack.clearDamage();

    // In headless mode the frame is already composited into the VkImage;
    // there is no DRM device to scan out to, so just count the frame.
    if (HeadlessService::isHeadless()) {
        HeadlessService::incrementFrameCount();
        noteShown();
    } else if (!comp->frameBusy()) {
        showFrames(c, num_outputs, nothing_new);
        if (!nothing_new) HeadlessService::incrementFrameCount();
    }
        // No display, so no page flip to report: this frame is as presented as it
        // gets. Wayland apps wait for this before they draw again.
        // (Nor if the frame turned out the same as the last.)
        if (!drm_ptr || nothing_new) {
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            shared::PresentFeedback fb{};
            fb.tv_sec_lo_  = static_cast<uint32_t>(now.tv_sec);
            fb.tv_nsec_    = static_cast<uint32_t>(now.tv_nsec);
            fb.refresh_ns_ = 16666667u;
            SendPresentFeedback(fb);
        }
    }  // end if (must_render)
    ScreenshotService::getInstance().tick(drm_ptr, cursor_x, cursor_y, must_render, LockService::isLocked() || dark);

    RemoteDesktopService::tick(must_render);

    // Drain remotely injected input from VNC clients and forward to focused app
    {
        auto injected = RemoteDesktopService::drainInjectedInput();
        if (!injected.empty()) g_scene_dirty = true;  // remote input moves things
        // Same handling as hardware input: focus on click, motion/scroll to the
        // surface under the pointer, shortcuts. (It used to go straight to the
        // focused surface, so a remote click never reached the window under it.)
        for (auto imsg : injected) handleInput(c, imsg);
    }

    // Drain virtual keyboard injected keys → focused surface. Each is a key as a
    // physical one is: pressed with its character, then let go, and through the input
    // method (its 한/영 key switches it; Korean is composed from the letters). They
    // were sent bare, as a release with no character, which text fields ignore.
    {
        auto vk_keys = VirtualKeyboardService::drainInjectedKeys();
        if (!vk_keys.empty()) g_scene_dirty = true;
        for (auto press : vk_keys) {
            press.value_b_ = 1;
            press.char_value_ = InputManager::charForKey(static_cast<uint32_t>(press.value_a_), (press.modifiers_ & 1u) != 0);
            shared::InputMessage release = press;
            release.value_b_ = 0;
            release.char_value_ = 0;
            const auto send = [](const std::shared_ptr<IpcSocket>& to, const shared::InputMessage& m) {
                (void)to->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
            };
            if (LockService::isLocked()) {
                if (auto ls = LockService::lockscreenClient()) {
                    send(ls, press);
                    send(ls, release);
                }
            } else {
                // A tap on the keyboard gives the shell the focus (it's the shell's): its
                // keys are for the window that had it before, while that's still open.
                uint32_t to = focused_surface;
                if (to == 999u && g_focus_before_grab && window_stack.isOpen(g_focus_before_grab)) to = g_focus_before_grab;
                if (!g_surface_clients.contains(to)) continue;
                const auto& client = g_surface_clients[to];
                if (!ImeService::FilterKeyPress(client, press)) send(client, press);
                if (!ImeService::FilterKeyPress(client, release)) send(client, release);
            }
        }
    }
}

}  // namespace fbx::xserver::compositor
