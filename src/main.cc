#include <cstdio>
#include "xserver/at_work.h"
#include "shared/app_data.h"
#include "xserver/security_context_service.h"
#include "xserver/aside.h"
#include "shared/personal_data.h"
#include "xkit/translator.h"
#include "xserver/xbus_reply.h"
#include "xserver/mic_input.h"
#include "xserver/compositor_loop.h"
#include "xserver/bluetooth_audio.h"
#include "xserver/compositor_state.h"
#include "xserver/fs_noexcept.h"
#include "xserver/key_repeat.h"
#include "xserver/lid_state.h"
#include "xserver/fetch_broker.h"
#include "xserver/process_service.h"
#include "xserver/install_service.h"
#include "xserver/buffer_releases.h"
#include "xserver/crash_handler.h"
#include "xserver/crash_reporter_service.h"
#include "xserver/drm_device.h"
#include "xserver/event_loop.h"
#include "xserver/shell_keeper.h"
#include "xserver/shell_watch.h"
#include "xserver/warm_pages.h"
#include <sys/user.h>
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
#include "xserver/a11y_settings_service.h"
#include "xserver/refresh_rate_service.h"
#include "xserver/screens_service.h"
#include "xserver/color_filter_service.h"
#include "xserver/dnd_service.h"
#include "xserver/proxy_service.h"
#include "xserver/focus_mode_service.h"
#include "xserver/nightlight_service.h"
#include <array>
#include "xserver/micmute_service.h"
#include "xserver/wakelock_service.h"
#include "xserver/gamemode_service.h"
#include "xserver/kbd_backlight_service.h"
#include "xserver/mono_audio_service.h"
#include "xserver/gps_service.h"
#include "xserver/modem_service.h"
#include "xserver/window_stack.h"
#include "xserver/window_decorator.h"
#include "xserver/vulkan_compositor.h"
#include "shared/gpu_order.h"
#include "xserver/ipc_socket.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/audio_service.h"
#include "xserver/sleep_service.h"
#include "xserver/priv_broker.h"
#include "xserver/airplane_mode_service.h"
#include "xserver/async_shell.h"
#include "xserver/bluetooth_service.h"
#include "xserver/sysadmin_parse.h"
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
#include "xserver/dns_config_service.h"
#include "xserver/update_service.h"
#include "xserver/terminal_service.h"
#include "xserver/login_service.h"
#include "xserver/session_service.h"
#include "xserver/udev_monitor.h"
#include "xserver/display_service.h"
#include "xserver/ime_service.h"
#include "xserver/mime_service.h"
#include "xserver/app_manager_service.h"
#include "xserver/app_settings.h"
#include "xserver/files_service.h"
#include "xserver/safe_store.h"
#include "xserver/settings_reset.h"
#include "xserver/auth_helper.h"
#include <filesystem>
#include <libudev.h>
#include "xserver/config_service.h"
#include "xserver/motion_engine.h"
#include "xserver/system_service.h"
#include "xserver/notification_service.h"
#include "xserver/power_service.h"
#include "xserver/print_service.h"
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
#include "xserver/data_helper.h"
#include "xserver/file_chooser_service.h"
#include "xserver/open_files_service.h"
#include "xserver/media_player_service.h"
#include "xserver/weather_service.h"
#include "xserver/wpa_ctrl.h"
#include "xserver/disk_service.h"
#include "xserver/sticks_service.h"
#include "xserver/font_manager_service.h"
#include "xserver/gamepad_manager.h"
#include "xserver/remote_desktop_service.h"
#include "xserver/remote_test.h"
#include "xserver/clock_service.h"
#include "xserver/virtual_keyboard_service.h"
#include "xserver/headless_service.h"
#include "xserver/socket_claim.h"
#include "xserver/shm_frame.h"
#include "shared/protocol.h"
#include "shared/logger.h"
#include "shared/event_log.h"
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
using namespace fbx::xserver::compositor;
using namespace fbx::xwayland;
using namespace fbx;

namespace fbx::xserver { bool SendToShell(const shared::XBusMessage&); }   // xbus_dispatcher.cc

static pid_t g_shell_pid = -1;
static pid_t g_session_group = -1;   // the shell's and its apps': the first shell's pid
static ShellKeeper g_shell_keeper;
static std::optional<ShellKeeper::Clock::time_point> g_shell_due;   // when to start the shell again
static ShellWatch g_shell_watch;                                     // whether it still answers
static std::optional<ShellKeeper::Clock::time_point> g_shell_frozen; // when it was stopped for it
static fbx::xserver::socketclaim::Mine g_socket_mine;                // the socket made, to remove only it at the end


// For the dispatcher's Window gate: did this client register the surface?
bool fbx::xserver::clientOwnsSurface(const IpcSocket* client, uint32_t surface_id) noexcept {
    auto it = g_surface_clients.find(surface_id);
    return it != g_surface_clients.end() && it->second.get() == client;
}

// An app's window is to cover the screen, or not any more: its own, and the one in use
// (one in the background can't take the screen).
void fbx::xserver::windowFullscreen(const IpcSocket* from, uint32_t surface_id, bool on) noexcept {
    if (!clientOwnsSurface(from, surface_id)) return;
    if (on && focused_surface != surface_id) return;
    (void)window_stack.setFullscreen(surface_id, on);
    g_scene_dirty = true;
}

// An app's window is to hold the pointer (a 3D page's looking around), or to let it go.
void fbx::xserver::windowHoldsPointer(const IpcSocket* from, uint32_t surface_id, bool on) noexcept {
    if (clientOwnsSurface(from, surface_id)) holdPointer(surface_id, on);
}

// Vulkan is to leave the GPU alone, here and in all that's started from here: the loader
// looks for lavapipe only.
static constexpr const char* kDriversVar = "VK_LOADER_DRIVERS_SELECT";
static bool renderInSoftware() noexcept {
    return !std::getenv(kDriversVar) && ::setenv(kDriversVar, "lvp_icd*", 1) == 0;
}
// The same when somebody named the drivers' files themselves (VK_DRIVER_FILES, or the older
// VK_ICD_FILENAMES: a driver that is being tried) and none of them can be used, or the file
// isn't there: the loader then looks at those files alone, lavapipe not among them, and
// the choice above finds nothing. The names are forgotten, here and in all that's started
// from here, and lavapipe is looked for where the system keeps its drivers. False: nobody
// had named any, so there's nothing more to try.
static bool renderInSoftwareOfTheSystem() noexcept {
    bool named = false;
    for (const char* var : {"VK_DRIVER_FILES", "VK_ICD_FILENAMES"})
        if (std::getenv(var)) named = ::unsetenv(var) == 0 || named;
    return named && ::setenv(kDriversVar, "lvp_icd*", 1) == 0;
}


// Can the display show what the compositor draws?
static bool displayShowsFrames(DrmDevice& drm, VulkanCompositor& comp) noexcept {
    if (!drm.canImportBuffers()) { LOG_ERROR("The display driver doesn't take buffers (no PRIME import)"); return false; }
    if (drm.outputs().empty()) return true;
    const auto& mode = drm.outputs()[0].mode;
    // Drawn straight into what the screen shows, in a layout it takes (tiles), if
    // the GPU draws in one; else drawn apart and copied into a linear buffer.
    for (size_t i = 0; i < drm.outputs().size(); ++i)
        comp.setScanoutModifiers(i, drm.scanoutModifiers(i, DRM_FORMAT_XRGB8888));
    for (int tries = 0; tries < 2; ++tries) {
        if (!comp.createTarget(0, mode.width_, mode.height_)) return false;
        auto fd = comp.exportTarget(0);
        if (!fd) { LOG_ERROR("The GPU's frames can't be passed to the display"); return false; }
        auto fb = drm.importFdAndAddFb(*fd, mode.width_, mode.height_, comp.getDrmFormat(0), comp.getStride(0),
                                       comp.getModifier(0));
        close(*fd);
        bool ok = fb.has_value() && drm.canShow(0, *fb);
        if (fb) (void)drmModeRmFB(drm.fd(), *fb);
        if (ok) {
            if (comp.getModifier(0) != 0)
                LOG_INFO("The GPU draws straight into what the screen shows (layout {:#x})", comp.getModifier(0));
            return true;
        }
        if (comp.getModifier(0) == 0) {
            if (!fb) LOG_ERROR("The display doesn't take the GPU's frames: {}", fb.error().message());
            else LOG_ERROR("The display can't show the GPU's frames ({} bytes per line)", comp.getStride(0));
            return false;
        }
        LOG_WARN("The display doesn't show the GPU's layout {:#x}: copying frames into linear ones",
                 comp.getModifier(0));
        for (size_t i = 0; i < drm.outputs().size(); ++i) comp.setScanoutModifiers(i, {});
    }
    return false;
}

// Release every DRM framebuffer object in the cache and clear it.
// Must be called before DRM master is dropped (i.e. before DrmDevice is destroyed).
// Safe to call with a null drm pointer (no-op).
static void releaseFbCache(DrmDevice* drm) noexcept {
    if (!drm || g_fb_cache.empty()) return;
    int freed = 0, failed = 0;
    for (const auto& [key, fb_id] : g_fb_cache) {
        if (drmModeRmFB(drm->fd(), fb_id) == 0) {
            ++freed;
        } else {
            std::cerr << "[drm] drmModeRmFB(fb=" << fb_id << ") failed: "
                      << strerror(errno) << "\n";
            ++failed;
        }
    }
    g_fb_cache.clear();
    std::cout << "[drm] Framebuffer cache released: "
              << freed << " freed, " << failed << " failed.\n";
}

// The shell's output. (A test run's is its own, so the live desktop's isn't lost.)
static std::string shellLog() {
    const char* own = g_headless ? std::getenv("FBX_SHELL_LOG") : nullptr;
    return own && *own ? own : "/tmp/xshell-boot.log";
}

static void start_shell(bool again) {
    std::cout << "[xserver] SPAWNING xshell...\n" << std::flush;
    // posix_spawn, not fork + setenv/open in the child (unsafe after fork in
    // this multi-threaded process — spawn_util.h). xshell leads its own process
    // group so it and every app it launches can be signalled as a unit on
    // shutdown (kill(-g_session_group, ...)); its output goes to shellLog().
    // The shell next to this binary (the same build or install), the one the
    // trust check accepts; libraries come from its RUNPATH, not the cwd.
    const std::string shell = spawn::firstExecutable({peer::ownDirectory() + "xshell", "/usr/local/bin/xshell"});
    // In the desktop's language: it, and the apps it opens, have their words in it.
    spawn::Options opt{.env = {{"XBUS_SOCKET", kSocketPath}, {"FBX_LOCALE", LocaleService::currentLocale()}},
                       .stdout_path = shellLog()};
    g_shell_pid = -1;
    if (again) {
        opt.env.emplace_back("FBX_SHELL_AGAIN", "1");   // (the session goes on: nothing is opened anew)
        // With the apps the last one started, still in its group, if there are any.
        opt.group = g_session_group;
        if (opt.group > 0) g_shell_pid = spawn::start(shell, "xshell", {}, opt);
        opt.group = 0;
    }
    if (g_shell_pid < 0) {
        opt.new_group = true;
        g_shell_pid = g_session_group = spawn::start(shell, "xshell", {}, opt);
    }
    if (g_shell_pid < 0) {
        std::cerr << "[xserver] FATAL: couldn't start xshell (no binary found)\n";
        fbx::event::error("The shell couldn't be started (no xshell found)");
    } else {
        g_shell_watch.begin(ShellWatch::Clock::now());
        if (again) fbx::event::info("The shell started again (pid " + std::to_string(g_shell_pid) + ")");
    }
}

void fbx::xserver::shellAnswered(const IpcSocket* from, uint32_t serial) noexcept {
    const auto it = g_surface_clients.find(999u);
    if (it != g_surface_clients.end() && it->second.get() == from)
        g_shell_watch.answered(serial, ShellWatch::Clock::now());
}

// Stopped (a debugger, ^Z): not frozen.
static bool shellStopped() noexcept {
#ifdef __FreeBSD__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, g_shell_pid};
    struct kinfo_proc kp{};
    size_t len = sizeof(kp);
    return ::sysctl(mib, 4, &kp, &len, nullptr, 0) == 0 && len == sizeof(kp) && kp.ki_stat == SSTOP;
#else
    return false;
#endif
}

// Is it still there to answer? Asked; or stopped, when it hasn't for long.
static void watch_shell(ShellWatch::Clock::time_point now) {
    if (g_shell_frozen) {   // stopped with SIGABRT (for a core, and its last words): or else
        if (now - *g_shell_frozen >= std::chrono::seconds(3)) {
            (void)::kill(g_shell_pid, SIGKILL);
            g_shell_frozen = now;
        }
        return;
    }
    switch (g_shell_watch.tick(now, shellStopped())) {
    case ShellWatch::Do::Nothing:
        break;
    case ShellWatch::Do::Ask: {
        const auto it = g_surface_clients.find(999u);   // (not yet, while it starts)
        if (it == g_surface_clients.end() || !it->second) break;
        shared::XBusMessage msg{};
        std::strncpy(msg.service_name_, "com.freebsdx.Shell", sizeof(msg.service_name_) - 1);
        msg.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::Alive);
        const uint32_t serial = g_shell_watch.serial();
        std::memcpy(msg.payload_, &serial, sizeof(serial));
        // (Not sendSurely: with no room for it, it isn't reading, which is what's asked.)
        (void)it->second->sendMessage({reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
        break;
    }
    case ShellWatch::Do::Stop:
        LOG_ERROR("The shell (pid {}) hasn't answered for {} s: it froze. Stopping it",
                  g_shell_pid, (g_shell_watch.answeredOnce() ? ShellWatch::kFrozen : ShellWatch::kStarting).count());
        (void)::kill(g_shell_pid, SIGABRT);
        g_shell_frozen = now;
        break;
    }
}

void spawn_shell() {
    g_shell_keeper.begin();
    g_shell_due.reset();
    start_shell(false);
}

// The shell ended while the session goes on: another is started. The windows are the
// apps', and locking is ours and the lock screen's: both stay as they are meanwhile.
static void tend_shell() {
    const auto now = ShellKeeper::Clock::now();
    if (g_shell_pid > 0) {
        int status = 0;
        const pid_t r = ::waitpid(g_shell_pid, &status, WNOHANG);
        if (r == 0 || (r < 0 && ::kill(g_shell_pid, 0) == 0)) {   // running
            watch_shell(now);
            return;
        }
        g_shell_watch.end();
        const bool froze = std::exchange(g_shell_frozen, std::nullopt).has_value();
        if (!froze && r > 0 && WIFEXITED(status) && WEXITSTATUS(status) == shared::kShellExitForLanguage) {
            // Told of another language: started again in it, at once (not a crash).
            fbx::event::info("The shell starts again in " + LocaleService::currentLocale());
            start_shell(true);
            return;
        }
        const std::string how = froze ? "froze, and was stopped" : r < 0 ? "ended"
            : WIFSIGNALED(status) ? std::string("crashed: ") + strsignal(WTERMSIG(status))
                                  : "ended with status " + std::to_string(WEXITSTATUS(status));
        // What it last said, kept from the next one's: in the session's log, just
        // above (xlogd), or in its own file, moved aside.
        const std::string log = shellLog();
        const bool own_file = !spawn::sessionLog();
        if (own_file) (void)::rename(log.c_str(), (log + ".crashed").c_str());
        const auto wait = g_shell_keeper.ended(now);
        fbx::event::error(std::format("The shell (pid {}) {}; {}. {}", g_shell_pid, how,
                  own_file ? "its log is " + log + ".crashed" : std::string("its last lines are above"),
                  wait ? "Starting another in " + std::to_string(wait->count()) + " s"
                       : std::string("It keeps ending: no other is started")));
        g_shell_pid = -1;
        if (wait) g_shell_due = now + *wait;
    }
    if (g_shell_due && now >= *g_shell_due) {
        g_shell_due.reset();
        start_shell(true);
    }
}

// Signal the desktop session (xshell + the apps it spawned) to exit. xshell
// leads its own process group (see start_shell), so one signal to -g_session_group
// reaches every app it launched.
//
// This is strictly fire-and-forget: it must NEVER block. An earlier version
// waited (blocking waitpid) for the group to die, but a child wedged in the
// kernel — e.g. stuck in a GPU/DRM ioctl — cannot be reaped even with SIGKILL,
// so the wait hung shutdown forever and froze the seat before the CRTC was
// restored. Orphans are reparented to init, which reaps them; by the time we
// return we have already handed the seat back, so a straggler is harmless.
static void shutdown_children() noexcept {
    FetchBroker::sessionEnds();
    if (g_session_group <= 0) return;
    std::cout << "[xserver] Signalling desktop session (pgrp " << g_session_group << ")...\n";
    kill(-g_session_group, SIGTERM);
    while (waitpid(-1, nullptr, WNOHANG) > 0) {}  // non-blocking reap of the already-dead
    g_shell_pid = g_session_group = -1;
}


// The shell's keyboard grab: while one of its popups that takes typing is open
// (search, launcher, quick note…), keys go to the shell; then back to the
// window that had them. (Super+Space opened search, but typing still went to
// the app underneath.)
void fbx::xserver::shellKeyboardGrab(bool on) noexcept {
    if (on) {
        focusShell();
    } else if (focused_surface == 999u) {
        if (g_focus_before_grab && g_surface_clients.contains(g_focus_before_grab))
            focused_surface = g_focus_before_grab;
        g_focus_before_grab = 0;
    }
}


// (Said at the end: a signal handler can't build a log line safely.)
static volatile sig_atomic_t g_stop_signal = 0;

void signal_handler(int sig) {
    g_stop_signal = sig;
    if (g_loop) g_loop->stop();
}

// ── VT console keyboard grab (keystroke-leak fix) ─────────────────────────────
// The compositor reads input from evdev/libinput, but the kernel ALSO delivers
// translated keystrokes to the active VT's tty — so on a real seat every key goes
// to BOTH the compositor and the shell on that VT (greeter passwords leaking into a
// console). Normally xsessiond silences it (it owns the VT); this grab is for
// when it doesn't — XSESSIOND_NATIVE_VT=0, an older xsessiond, or xsessiond
// gone mid-session. FreeBSD has no K_OFF, so we use K_CODE (the tty gets raw keycodes
// instead of ASCII → nothing readable leaks), and restore the saved mode on
// teardown. The controlling tty is the VT we were launched from (the active
// console), which is owned by the logged-in user, so no root is needed.
static int g_vt_fd = -1;
static int g_vt_saved_kbmode = -1;

static void grabConsoleKeyboard() noexcept {
    if (g_vt_fd >= 0) return;
    int fd = ::open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        const char* n = ::ttyname(STDIN_FILENO);
        if (n) fd = ::open(n, O_RDWR | O_NOCTTY | O_CLOEXEC);
    }
    if (fd < 0) { LOG_WARN("VT keyboard grab: no controlling tty ({})", strerror(errno)); return; }
    int mode = -1;
    if (::ioctl(fd, KDGKBMODE, &mode) == 0) g_vt_saved_kbmode = mode;
    if (::ioctl(fd, KDSKBMODE, K_CODE) != 0) {
        LOG_WARN("VT keyboard grab failed (KDSKBMODE): {}", strerror(errno));
        ::close(fd);
        return;
    }
    g_vt_fd = fd;
    LOG_INFO("VT keyboard grabbed (KDSKBMODE K_CODE) — console keystroke leak suppressed");
}

static void restoreConsoleKeyboard() noexcept {
    if (g_vt_fd < 0) return;
    (void)::ioctl(g_vt_fd, KDSKBMODE, g_vt_saved_kbmode >= 0 ? g_vt_saved_kbmode : K_XLATE);
    ::close(g_vt_fd);
    g_vt_fd = -1;
    LOG_INFO("VT keyboard restored (KDSKBMODE)");
}

// --session: this desktop is a person's own, started by xsessiond (design §17):
// signing out ends it, and xsessiond brings the sign-in screen back.
static bool g_own_session = false;

// Switch user (design §17 step 5): locked first, then (once a locked frame is up,
// or 2 s on) this desktop asks xsessiond to go behind.
static std::atomic<bool> g_switch_due{false};
static std::chrono::steady_clock::time_point g_switch_since;
// The loop's two quick timers, and how often: slower while the screen is dark.
constexpr int kFrameTimer = 1, kFrameMs = 16, kDarkFrameMs = 100;
constexpr int kSeatTimer = 6, kSeatMs = 50, kDarkSeatMs = 250;

static void switchUserTick() {
    if (!g_switch_due) return;
    if (!g_last_shown_secure && std::chrono::steady_clock::now() - g_switch_since < std::chrono::seconds(2)) {
        g_redraw_asked = true;
        return;
    }
    g_switch_due = false;
    const int32_t r = g_native_vt ? g_native_vt->showSignIn() : -ENODEV;
    if (r == 1) {
        fbx::event::info("Switched user: this desktop is open behind, locked");
        // Behind: nothing heard (players paused), and no dimming, locking or
        // sleeping on its timers: the desktop in front has the machine.
        SessionService::setBehind(true);
        AudioService::getInstance().setBehind(true);
        MediaPlayerService::broadcastMediaKey(1);   // (pause)
        fbx::event::info("Behind: sound off, players paused, idle and battery timers stopped");
    } else {
        fbx::event::warn("Switch user refused by xsessiond (" + std::to_string(r) + ")");
    }
}
// A headless desktop xsessiond started in a test takes a pretend seat (FBX_TEST_SEAT:
// a scratch device it may open), so switching user can be tried without a screen.
static std::unique_ptr<XsessiondDeviceManager> g_test_seat;
static std::vector<SeatDevice> g_test_seat_devices;

// The desktop's screens from now on, the windows and the pointer each staying on its own.
static void putScreens(const std::vector<OutputInfo>& layout, bool second_left) {
    const std::vector<OutputInfo> before = window_stack.outputLayout();
    window_stack.setSecondLeft(second_left);
    window_stack.setOutputLayout(layout);
    std::tie(cursor_x, cursor_y) = window_stack.keepPointer(window_stack.followX(cursor_x, before), cursor_y);
    DisplayService::setOutputs(window_stack.outputLayout());
    DisplayService::BroadcastOutputChanged();
}

static screens::Use g_screens;   // how the laptop's screen and a monitor are used now
static bool g_screens_stale = false;   // a monitor came or went since they were arranged

// Headless, a laptop's screen, and a monitor and a lid that are only told of: in the file
// FBX_TEST_SCREENS names, "monitor 2560x1440 NAME", "modes 3840x2160@30 2560x1440@60 ..."
// (what it offers besides) and "lid shut", read again as it changes.
static void startTestScreens(VulkanCompositor& comp, EventLoop& loop, uint32_t w, uint32_t h) {
    struct Fake {
        uint32_t w{0}, h{0}; std::string name; bool lid{false}; std::vector<fbx::shared::ScreenMode> modes;
        bool operator==(const Fake&) const = default;
    };
    static Fake fake;
    static screens::Use how;
    static VulkanCompositor* const c = &comp;
    static const uint32_t own_w = w, own_h = h;
    const char* file = std::getenv("FBX_TEST_SCREENS");
    static const std::string path = file ? file : "";
    static const auto look = [] {
        Fake f;
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);) {
            std::istringstream words(line);
            std::string what, size;
            words >> what >> size;
            if (what == "lid") f.lid = size == "shut";
            if (what == "monitor" && std::sscanf(size.c_str(), "%ux%u", &f.w, &f.h) == 2) words >> f.name;
            for (std::string m = size; what == "modes" && !m.empty(); m.clear(), words >> m) {
                unsigned mw = 0, mh = 0, hz = 0;
                if (std::sscanf(m.c_str(), "%ux%u@%u", &mw, &mh, &hz) == 3)
                    f.modes.push_back({static_cast<uint16_t>(mw), static_cast<uint16_t>(mh), static_cast<uint16_t>(hz)});
            }
        }
        if (f.w) f.modes.insert(f.modes.begin(), {static_cast<uint16_t>(f.w), static_cast<uint16_t>(f.h), 60});
        return f;
    };
    static const auto key = [] { return std::hash<std::string>{}(fake.name) | 1; };
    // Its size: at the mode chosen for it, or the one it prefers (its "monitor" line's).
    static const auto shown = []() -> std::pair<uint32_t, uint32_t> {
        const auto m = ScreensService::modeFor(key());
        if (m && std::ranges::contains(fake.modes, *m)) return {m->w_, m->h_};
        return {fake.w, fake.h};
    };
    static const auto at = [](bool of_monitor) -> std::optional<size_t> {
        if (of_monitor ? !(fake.w && how.monitor) : !how.laptop) return std::nullopt;
        return (how.laptop && fake.w && how.monitor && of_monitor != how.monitor_first) ? 1 : 0;
    };
    if (!path.empty()) fake = look();
    ScreensService::init({
        .monitor = [] { return fake.w ? std::hash<std::string>{}(fake.name) | 1 : uint64_t{0}; },
        .name = [] { return fake.name; },
        .size = [](bool of_monitor) -> ScreensService::Size {
            if (!of_monitor || how.same) return {own_w, own_h};
            return {shown().first, shown().second};
        },
        .can_same = [] { return fake.w >= own_w && fake.h >= own_h; },
        .lid_shut = [] { return fake.lid; },
        .use = [](const screens::Use& use) {
            how = use;
            std::vector<OutputInfo> layout;
            const auto screen = [&](uint32_t pw, uint32_t ph, uint64_t key) {
                (void)c->createTarget(layout.size(), pw, ph);
                OutputInfo oi{};
                oi.phys_width_ = oi.width_ = static_cast<float>(pw);
                oi.phys_height_ = oi.height_ = static_cast<float>(ph);
                oi.monitor_ = key;
                layout.push_back(oi);
            };
            const auto monitor = [&] { if (fake.w && use.monitor) screen(use.same ? own_w : shown().first, use.same ? own_h : shown().second, key()); };
            if (use.monitor_first) monitor();
            if (use.laptop) screen(own_w, own_h, 2);
            if (!use.monitor_first) monitor();
            c->trimOutputs(layout.size());
            c->damageAll();
            if (use.same && layout.size() > 1) layout.resize(1);
            putScreens(layout, use.second_left);
            g_redraw_asked = true;
            return true;
        },
        .scale = [](bool of_monitor, float scale) {
            const auto on = at(of_monitor);
            if (on && *on < window_stack.outputLayout().size()) DisplayService::applyOutputScale(&window_stack, *on, scale);
        },
        .modes = [] { return fake.modes; },
        .preferred = []() -> fbx::shared::ScreenMode { return fake.modes.empty() ? fbx::shared::ScreenMode{} : fake.modes.front(); },
        .mode = []() -> fbx::shared::ScreenMode {
            if (!fake.w || !how.monitor) return {};
            const auto m = ScreensService::modeFor(key());
            if (m && std::ranges::contains(fake.modes, *m)) return *m;
            return {static_cast<uint16_t>(fake.w), static_cast<uint16_t>(fake.h), 60};
        },
        .relight = [] { ScreensService::changed(); },
    });
    if (path.empty()) return;
    (void)loop.addTimer(77, 200, [] {
        const Fake now = look();
        if (now == fake) return;
        fake = now;
        ScreensService::changed();
    });
}

int main(int argc, char** argv) {
    // Unbuffer stdout so shutdown/teardown progress is written to a redirected
    // log immediately. Otherwise, when stdout is a file, buffered std::cout
    // output is lost if the process wedges or is killed during teardown — which
    // is exactly when we most need to see how far it got.
    setvbuf(stdout, nullptr, _IONBF, 0);
    theAside().ready();
    startReadingAhead();

    bool     enable_input = true;
    bool     virtual_boot = false;
    bool     headless     = false;
    bool     with_shell   = false;
    bool     sign_in_only = false;
    // Dev/testing: boot straight to the desktop, skipping the login greeter.
    // Enabled by --no-greeter or FREEBSDX_SKIP_GREETER=1 (=0 disables).
    const char* sg_env = std::getenv("FREEBSDX_SKIP_GREETER");
    bool     skip_greeter = sg_env && std::string_view(sg_env) != "0";
    uint32_t headless_w   = 1920;
    int      headless_scale_pct = 100;   // --headless-scale
    uint32_t headless_h   = 1080;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg{argv[i]};
        if (arg == "--no-input")  enable_input = false;
        if (arg == "--virtual")   virtual_boot = true;
        if (arg == "--no-greeter") skip_greeter = true;
        // Started by xsessiond (design §17): the sign-in screen only, which ends
        // once someone's password is right (xsessiond then starts their desktop);
        // or that person's desktop, which ends when they sign out.
        if (arg == "--sign-in-only") { sign_in_only = true; skip_greeter = false; }
        if (arg == "--session") { g_own_session = true; skip_greeter = true; }
        if (arg == "--with-shell") with_shell = skip_greeter = true;   // --headless: and the shell, as after logging in
        if (arg == "--headless") { headless = true; virtual_boot = true; g_headless = true; fbx::xserver::FetchBroker::allowTestPorts(); fbx::xserver::UpdateService::withoutPkg(); fbx::xserver::DnsConfigService::write_resolv_conf = [](const std::string&) { return ::getenv("FBX_TEST_DNS_REFUSED") ? fbx::xserver::kBrokerUnreachable : 0; }; WeatherService::offline(); fbx::xserver::wpa::readsOnly(); ::setenv("FBX_NO_SYSLOG", "1", 1); }
        if (arg.starts_with("--remote-test=")) {   // a test runner's, on the real screen (remote_test.h)
            auto token = remote_test::takeToken(std::string(arg.substr(14)));
            if (token.empty()) {
                std::cerr << "freebsdx: --remote-test: not a secret file of ours alone\n";
                return 1;
            }
            HeadlessService::allowRemoteTest(std::move(token));
        }
        if (arg == "--strict-shell-trust") g_strict_shell_trust = true;
        if (arg.starts_with("--headless-scale=")) {   // percent, as Settings offers: 100 150 200 300
            const auto pct = std::atoi(std::string(arg.substr(17)).c_str());
            if (pct >= 50 && pct <= 400) headless_scale_pct = pct;
        }
        if (arg.starts_with("--headless-size=")) {
            auto sz = arg.substr(16);
            auto xp = sz.find('x');
            if (xp != std::string_view::npos) {
                headless_w = static_cast<uint32_t>(
                    std::stoul(std::string(sz.substr(0, xp))));
                headless_h = static_cast<uint32_t>(
                    std::stoul(std::string(sz.substr(xp + 1))));
            }
        }
    }

    Logger::init("freebsdx");
    LOG_INFO("Starting freebsdx master server...");

    // Each app's data where it's kept now (shared/app_data.h): what was scattered in
    // the home folder is moved, once, before anything opens it. (Where an old copy was
    // still there beside the new one, what was kept is said in the log.)
    for (const auto& told : fbx::shared::appdata::moveOld()) fbx::event::info("App data: " + told);

    // Dump a backtrace to the log + the desktop folder's crashes on a fatal fault, then
    // re-raise for a core. Installed before anything else can crash.
    installCrashHandler("freebsdx");

    // The socket: never another desktop's (socket_claim.h). Checked before the seat, the
    // screen or anything else is touched, so a second compositor leaves the first as it was.
    {
        const char* asked = std::getenv("XBUS_SOCKET");
        if (headless && !(asked && *asked)) {
            LOG_ERROR("A headless run needs a socket of its own: set XBUS_SOCKET (never {}, the desktop's).", kSocketPath);
            return 1;
        }
        switch (socketclaim::stateOf(kSocketPath)) {
        case socketclaim::State::Live:
            LOG_ERROR("Another desktop is running on {}: not starting. A second one needs XBUS_SOCKET set to a socket of its own.", kSocketPath);
            return 1;
        case socketclaim::State::NotASocket:
            LOG_ERROR("{} is there and isn't a socket: not starting (it's left as it is).", kSocketPath);
            return 1;
        case socketclaim::State::Stale:
            LOG_INFO("Removing {}: nobody was listening on it", kSocketPath);
            (void)::unlink(kSocketPath);
            break;
        case socketclaim::State::Absent: break;
        }
    }
    ::setenv("XBUS_SOCKET", kSocketPath, 1);
    // "Reset my settings", asked for before the desktop started again: now, with no other
    // desktop of this person's running and nothing read yet.
    if (const auto done = reset::apply(reset::places(), ::time(nullptr)); !done.empty()) fbx::event::info(done);
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    // Ignore SIGPIPE: the compositor writes to many client sockets (XBus, greeter,
    // app surfaces) that can close at any moment — notably the greeter socket during
    // the login→desktop handoff, where startSession() kills the greeter and a
    // subsequent write would raise SIGPIPE whose default action (terminate, no core)
    // took down the whole server. With it ignored, those writes fail with EPIPE,
    // which the socket code already handles.
    signal(SIGPIPE, SIG_IGN);

    auto loop_res = EventLoop::create();
    if (!loop_res) return 1;
    std::shared_ptr<EventLoop> loop = std::move(loop_res.value());
    g_loop = loop;
    if (g_stop_signal != 0) loop->stop();         // (it came before there was a loop to stop)

    // xsession stop / restart: shut down as on SIGTERM; a restart exits with
    // kRestartExitCode, which startx starts the desktop again on.
    // A root action only an administrator may do, asked by someone who isn't one.
    setOnNeedsAdministrator([](std::string_view verb) {
        const auto what = privops::needsAdministrator(verb);
        // (From any thread. What only they may do is put in words later, on the event loop.)
        svc::tell({"System", "Ask an administrator", what.empty() ? Words("Only an administrator of this computer can do that.")
                                                                  : Words("Only an administrator can: {0}.", Words::kSay + std::string(what)), 8000, true});
        fbx::event::warn("Refused, not an administrator: " + std::string(verb));
    });

    if (sign_in_only)
        LoginService::setHandOver([&loop] {
            fbx::event::info("Sign-in screen done: handed over to xsessiond");
            g_exit_code = 0;
            loop->stop();
        });

    XBusDispatcher::OnSessionEnd([&loop](bool restart) {
        fbx::event::info(restart ? "Desktop restart asked for" : "Desktop stop asked for (xsession stop)");
        g_exit_code = restart ? shared::kSessionRestartExitCode : 0;
        loop->stop();
    });

    XBusDispatcher::OnRaise([](uint32_t sid) {
        if (sid == shared::kDesktopSurfaceId) window_stack.liftAgain();   // (its question, over the windows)
        focused_surface = sid;
        g_scene_dirty = true;
        endSwitcher();            // (one of its pictures was clicked)
    });
    XBusDispatcher::OnWorkspace(goToWorkspace);
    XBusDispatcher::OnWindow([](uint32_t sid, bool close) {
        if (close) closeWindow(sid);
        else minimizeWindow(sid);
    });
    ProcessService::onEnd([](pid_t pid) { return askProgram(pid); });
    // Before the person signs out, restarts or switches off: the shell asks who's left
    // until nobody is, and only then ends the desktop (every other way out is at once).
    XBusDispatcher::OnAskToClose([](bool begin) {
        shared::DesktopCloseReply r{};
        r.locked_ = LockService::isLocked() ? 1u : 0u;
        if (r.locked_) return r;
        if (begin) for (const uint32_t id : g_close_requests.waiting(CloseRequests::Clock::now())) closeWindow(id);
        for (const uint32_t id : g_close_requests.waiting(CloseRequests::Clock::now())) {
            if (!g_surface_clients.contains(id)) continue;
            if (r.left_++ > 0) continue;
            r.window_ = id;
            for (const Window& w : window_stack.getWindows()) {
                if (w.surface_id_ != id) continue;
                size_t n = std::min(w.title_.size(), sizeof(r.title_) - 1);
                while (n < w.title_.size() && n > 0 && (static_cast<unsigned char>(w.title_[n]) & 0xC0) == 0x80) --n;   // (between letters)
                std::memcpy(r.title_, w.title_.data(), n);
            }
        }
        // The windows first: one may be the Terminal's or the Files app's own question.
        if (r.left_ == 0) {
            if (const std::string program = TerminalService::busyWith(); !program.empty()) {
                r.left_ = 1;
                r.what_ = shared::DesktopCloseReply::Program;
                std::strncpy(r.title_, program.c_str(), sizeof(r.title_) - 1);
            } else if (FilesService::busy()) {
                r.left_ = 1;
                r.what_ = shared::DesktopCloseReply::FilesJob;
                // It may wait for an answer itself: the shell brings that question to the front.
                if (const auto who = FilesService::asking())
                    for (const auto& [id, client] : g_surface_clients)
                        if (client == who) { r.what_ = shared::DesktopCloseReply::FilesQuestion; r.window_ = id; }
            }
        }
        return r;
    });
    XBusDispatcher::OnLeave([](const shared::DesktopLeave& leave) {
        shared::XBusMessage m{};
        m.magic_ = shared::XBUS_MAGIC;
        m.opcode_ = static_cast<uint32_t>(shared::DesktopSessionOpcode::Leave);
        std::strncpy(m.service_name_, "com.freebsdx.Session", sizeof(m.service_name_) - 1);
        std::memcpy(m.payload_, &leave, sizeof(leave));
        return g_surface_clients.contains(999u) && SendToShell(m);   // (other trusted ones hear it too)
    });

    ProxyService::init();                                     // (before anything that's started gets its environment)

    // The Browser going on to another site in a new process: its window where the old
    // one was, the same size (told, so it lays out for it), and the one in front.
    // (Told its size at once, and shown once it has drawn at it: the old one, which ends
    // when `placed` is called, stays till then.)
    FetchBroker::onLanguage([] { return LocaleService::currentLocale(); });
    FetchBroker::onHandoff([](const shared::XBusMessage& m) { return SendToShell(m); },
                           [](const IpcSocket* from, const IpcSocket* to, std::function<void()> placed) {
        uint32_t old_id = 0, new_id = 0;
        for (const auto& [id, sock] : g_surface_clients) {
            if (g_subsurface_ids.contains(id) || g_layer_surface_ids.contains(id)) continue;
            if (sock.get() == from && !old_id) old_id = id;
            if (sock.get() == to && !new_id) new_id = id;
        }
        const auto size = old_id && new_id ? window_stack.takePlaceOf(new_id, old_id) : std::nullopt;
        if (!size) {
            if (new_id) releaseHandoffHold(new_id);                 // (no place to take: shown as it is)
            else if (to) handoffBeforeWindow(to);                    // (its window, when it comes, isn't held)
            swapWhenDrawn(0, 0, -100, -100, std::move(placed));   // (next tick: nothing to wait for)
            return;
        }
        window_stack.holdBack(new_id);
        RenderMessage cfg{
            .surface_id_ = new_id,
            .status_     = RenderMessageStatus::ConfigureRequest,
            .width_      = static_cast<uint32_t>(size->width_),
            .height_     = static_cast<uint32_t>(size->height_)
        };
        (void)g_surface_clients[new_id]->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
        const auto asked = std::chrono::steady_clock::now();
        swapWhenDrawn(new_id, old_id, size->width_, size->height_, [old_id, new_id, asked, placed = std::move(placed)] {
            if (g_surface_clients.contains(new_id) && window_stack.takePlaceOf(new_id, old_id)) {
                std::cout << "[xserver] Browsing handed from window " << old_id << " to " << new_id << " (after "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - asked).count() << " ms)\n";
                focused_surface = new_id;
                window_stack.raiseToFocus(new_id);
                g_scene_dirty = true;
            }
            if (placed) placed();
        });
    });

    // The Browser's tabs: another tab of a group shown where the one in front is; the
    // taskbar then has the group's one button, with that tab's title.
    FetchBroker::onTabs([](const IpcSocket* from, const IpcSocket* to, std::function<void()> shown) {
        uint32_t old_id = 0, new_id = 0;
        for (const auto& [id, sock] : g_surface_clients) {
            if (g_subsurface_ids.contains(id) || g_layer_surface_ids.contains(id)) continue;
            if (sock.get() == from && !old_id) old_id = id;
            if (sock.get() == to && !new_id) new_id = id;
        }
        // (One on its way there already: once is enough, and asking again would show it
        // before it has drawn.)
        if (!shown && old_id && swapWaitingFor(old_id)) {
            // A new tab opened meanwhile goes behind. (Left where it was, it came up by itself
            // seconds later, as a window of its own.)
            if (new_id && heldForHandoff(new_id)) {
                if (const auto size = window_stack.putTabBehind(new_id, old_id)) {
                    releaseHandoffHold(new_id);
                    RenderMessage cfg{
                        .surface_id_ = new_id,
                        .status_     = RenderMessageStatus::ConfigureRequest,
                        .width_      = static_cast<uint32_t>(size->width_),
                        .height_     = static_cast<uint32_t>(size->height_)
                    };
                    (void)g_surface_clients[new_id]->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
                    tellSeen(new_id, false);
                    RebuildAndBroadcastWindowList(&window_stack);
                }
            }
            return;
        }
        // (The second half of a tab opened behind, the one before it back in front: not when
        // that one is on its way out for another tab, which would be put behind instead.)
        if (!shown && new_id && swapWaitingForOther(new_id, old_id)) return;
        const auto size = old_id && new_id ? window_stack.takePlaceOf(new_id, old_id) : std::nullopt;
        if (!size) {
            if (shown) shown();
            return;
        }
        // Told its size, and to draw, at once; put in front once it has drawn at it (a
        // new tab hasn't drawn at all yet), the old one shown till then.
        window_stack.holdBack(new_id);
        RenderMessage cfg{
            .surface_id_ = new_id,
            .status_     = RenderMessageStatus::ConfigureRequest,
            .width_      = static_cast<uint32_t>(size->width_),
            .height_     = static_cast<uint32_t>(size->height_)
        };
        (void)g_surface_clients[new_id]->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
        tellSeen(new_id, true);
        swapWhenDrawn(new_id, old_id, size->width_, size->height_, [old_id, new_id, shown = std::move(shown)] {
            if (!g_surface_clients.contains(new_id) || !window_stack.showTabInPlaceOf(new_id, old_id)) {
                if (shown) shown();
                return;
            }
            focused_surface = new_id;
            window_stack.raiseToFocus(new_id);
            // Each told: the one in front draws, the one behind needn't (nor run its page
            // fast). (Again for the one in front: a swap done before this may have said not.)
            tellSeen(old_id, false);
            tellSeen(new_id, true);
            RebuildAndBroadcastWindowList(&window_stack);
            g_scene_dirty = true;
            if (shown) shown();
        });
    }, [](const IpcSocket* c) {
        for (const auto& [id, sock] : g_surface_clients)
            if (sock.get() == c && !g_subsurface_ids.contains(id) && !g_layer_surface_ids.contains(id)) return window_stack.windowTitle(id);
        return std::string{};
    }, [](const std::shared_ptr<IpcSocket>& tab) { endTab(tab); },
       [](const std::shared_ptr<IpcSocket>& tab) { return askTab(tab, false); });

    // HiDPI: a new scale goes to every window that draws at it (protocol.h's kScales),
    // with the logical size it's to draw at (the shell's: the screen's, which changed).
    DisplayService::setOnScaleApplied([](size_t idx, float scale) {
        if (idx != 0) return;   // (windows are drawn at output 0's scale)
        for (const auto& told : window_stack.rescaled()) {
            const auto client = g_surface_clients.find(told.surface_id);
            if (client == g_surface_clients.end() || !client->second) continue;
            RenderMessage cfg{};
            cfg.surface_id_ = told.surface_id;
            cfg.status_ = RenderMessageStatus::ConfigureRequest;
            cfg.width_ = told.width;
            cfg.height_ = told.height;
            cfg.stride_ = told.is;
            cfg.geom_x_ = static_cast<int32_t>(shared::kScales);
            cfg.damage_x_ = scale;
            (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&cfg), sizeof(cfg)});
        }
        g_scene_dirty = true;
    });

    // In headless mode the virtual dimensions come from --headless-size (default 1920x1080).
    // In hardware mode they are overridden below by the DRM primary output's native mode.
    uint32_t screen_w = headless ? headless_w : 1920;
    uint32_t screen_h = headless ? headless_h : 1080;
    std::unique_ptr<ISeatManager> seat = nullptr;
    std::unique_ptr<DrmDevice> drm = nullptr;
    // Where the sign-in screen (or the desktop before) left the pointer: it goes on from there
    // (it showed there, and then jumped to the middle of the screen).
    std::optional<DrmDevice::HandedPointer> handed_pointer;
    std::unique_ptr<InputManager> input = nullptr;

    if (enable_input && !virtual_boot) {
        // The seat comes from xsessiond (it does seatd's job; there is no seatd):
        // devices through its broker, VT switching through its SeatDisable/
        // SeatEnable pushes (gating rendering via g_seat_active). Without it there
        // is no display to drive, so say so and stop.
        {
            auto br_res = XsessiondDeviceManager::create();
            if (!br_res) {
                LOG_ERROR("[seat] can't reach xsessiond ({}) — it provides the display and "
                          "input devices. Start it: service xsessiond start",
                          br_res.error().message());
                std::cerr << "freebsdx: xsessiond isn't running (service xsessiond start)\n";
                return 1;
            }
            {
                XsessiondDeviceManager* broker = br_res->get();
                broker->setActivationHandlers(
                    []() { g_seat_active = false;
                           LOG_INFO("[seat] SeatDisable — GPU quiesced (VT switched away)"); },
                    []() { g_seat_active = true; g_scene_dirty = true; g_show_whole = true;
                           LOG_INFO("[seat] SeatEnable — reacquired seat, repainting"); });
                // Native seat: let xsessiond own the VT before any device is opened
                // (it only hands devices to the seat's owner once there is one).
                // Default on; XSESSIOND_NATIVE_VT=0 keeps the old way (our own
                // keyboard grab, no VT switching). An older xsessiond that doesn't
                // know TakeSeat ends up the same way.
                if (const char* nv = ::getenv("XSESSIOND_NATIVE_VT"); !(nv && nv[0] == '0')) {
                    if (broker->takeSeat()) {
                        g_native_vt = broker;
                        LOG_INFO("[seat] xsessiond owns the VT (native seat: Ctrl+Alt+Fn switches)");
                    } else if (broker->refusedUs()) {
                        // Without it there's no keyboard or mouse: a sign-in screen nothing can
                        // reach, that then went dark. Say so and stop.
                        char self[PATH_MAX] = {};   // (its real file: out-icons/freebsdx, not out/)
                        size_t n = sizeof(self) - 1;
                        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
                        if (::sysctl(mib, 4, self, &n, nullptr, 0) != 0) self[0] = '\0';
                        LOG_ERROR("[seat] xsessiond doesn't serve this program ({}): it isn't in "
                                  "xsessiond_compositor in /etc/rc.conf, or xsessiond is older and "
                                  "looked the paths up when it started (sudo service xsessiond restart)", self);
                        std::cerr << "freebsdx: xsessiond refused " << self << " — add it to xsessiond_compositor "
                                     "in /etc/rc.conf, or restart xsessiond (sudo service xsessiond restart)\n";
                        return 1;
                    } else {
                        LOG_WARN("[seat] xsessiond didn't take the VT (older daemon?) — "
                                 "keeping our own keyboard grab, no VT switching");
                    }
                }
                seat = std::move(br_res.value());
                // Drive dispatch() from the event loop so activation events are
                // handled; this is what makes the broker path safe on a VT switch.
                // If xsessiond goes away (service stop/restart) its socket reads as
                // EOF for good — and kqueue would call us for it on every pass.
                // Stop listening; with the native seat, take the console keyboard
                // back ourselves (xsessiond restored it as it stopped) and keep
                // drawing even if a switch was under way.
                (void)loop->addFd(seat->getFd(), [s = seat.get(), lp = loop.get(), broker]() {
                    if (s->dispatch()) return;
                    lp->removeFd(broker->getFd());
                    LOG_WARN("[seat] lost xsessiond — no more VT switching or device opens");
                    if (g_native_vt) {
                        g_native_vt = nullptr;
                        g_seat_active = true;
                        g_scene_dirty = g_show_whole = true;
                        grabConsoleKeyboard();
                    }
                });
                // A push read while a request waited for its reply was set aside;
                // the socket won't read as ready for it again, so look regularly.
                (void)loop->addTimer(kSeatTimer, kSeatMs, [broker]() {
                    if (broker->hasPendingActivation()) (void)broker->dispatch();
                });
                LOG_INFO("[seat] devices from xsessiond");
            }
        }
        if (seat) {
            auto drm_res = DrmDevice::create(*seat);
            if (drm_res) {
                drm = std::move(drm_res.value());
                // The monitor at the mode chosen for it (Settings > Display), from the first lighting.
                drm->setModeChooser([](uint64_t key) -> std::optional<refresh::Mode> {
                    const auto m = ScreensService::modeFor(key);
                    if (!m) return std::nullopt;
                    return refresh::Mode{m->w_, m->h_, m->hz_};
                });
                (void)drm->discoverResources();
                handed_pointer = drm->handedPointer();
                // Use primary output's native resolution for the primary screen dimensions
                if (!drm->outputs().empty() && drm->outputs()[0].mode.connected_) {
                    screen_w = drm->outputs()[0].mode.width_;
                    screen_h = drm->outputs()[0].mode.height_;
                }
            }
            // A remote test's desktop is open, with nobody at it: the machine's own
            // keyboard and mouse do nothing (and can't disturb the test).
            if (HeadlessService::isRemoteTest()) LOG_INFO("[input] remote test: the machine's own input is ignored");
            else if (auto input_res = InputManager::create(seat.get()); input_res) {
                input = std::move(input_res.value());
                input->setScreenSize(screen_w, screen_h);
                input->setPointerQuery([] { return std::pair{cursor_x, cursor_y}; });
            }
        }
    } else {
        if (virtual_boot) LOG_INFO("VIRTUAL BOOT active. Bypassing hardware ignition.");
        else LOG_INFO("Headless mode active. Bypassing hardware ignition.");
        if (const char* dev = std::getenv("FBX_TEST_SEAT"); headless && dev && dev[0] == '/') {
            if (auto br = XsessiondDeviceManager::create(); br && (*br)->takeSeat()) {
                if (auto d = (*br)->openDevice(dev); d) g_test_seat_devices.push_back(std::move(*d));
                g_test_seat = std::move(*br);
                g_native_vt = g_test_seat.get();
                (void)loop->addFd(g_test_seat->getFd(), [s = g_test_seat.get()]() { (void)s->dispatch(); });
                (void)loop->addTimer(kSeatTimer, kSeatMs, [s = g_test_seat.get()]() {
                    if (s->hasPendingActivation()) (void)s->dispatch();
                });
                LOG_INFO("[seat] a test seat from xsessiond (headless)");
            } else {
                LOG_WARN("[seat] FBX_TEST_SEAT: xsessiond gave no seat");
            }
        }
    }

    window_stack.setScreenSize(static_cast<float>(screen_w), static_cast<float>(screen_h));
    LoadTheme();
    PowerProfileService::init();
    SeatService::init();
    CameraService::init(headless);
    AccountsService::init(headless);
    AccountsService::onReset([](const char* login, const char* password) { return pamAuthenticateFull("freebsdx", login, password); },
                             [] { XBusDispatcher::endSession(true); });
    TrayService::init();
    ClipboardHistoryService::init();
    SecurityEventsService::init();
    AppSandboxService::init();
    LocaleService::init();
    // GPS: start the NMEA receiver reader if a device is present. With no device
    // the service still answers from a manually-configured gps.lat/gps.lon.
    GpsService::init();
    ModemService::init();
    // Apply the persisted scroll direction to input devices, and re-apply live
    // when com.freebsdx.ScrollDir changes. (No-op in headless: input is null.)
    ScrollDirService::init([in = input.get()](bool natural) {
        if (in) in->setNaturalScroll(natural);
    });
    // Apply the persisted touchpad enable/disable to input devices, live on change.
    TouchpadService::init([in = input.get()](bool enabled) {
        if (in) in->setTouchpadEnabled(enabled);
    });
    // Apply persisted pointer prefs (speed/accel/tap) to libinput, live on change.
    PointerService::init([in = input.get()](uint32_t speed, bool accel, bool tap) {
        if (in) in->setPointerConfig(speed, accel, tap);
    }, [in = input.get(), test = headless && std::getenv("FBX_TEST_TOUCHPAD")] { return in ? in->hasTouchpad() : test; });
    setUserAppsDir([] { return AppManagerService::appsDir(); });
    aside([] { learnAppNames(); });
    // What the services keep of an app in memory, read again once its data's deleted
    // (Settings > Apps > Reset, or uninstalled with its data).
    DataHelper::init(loop.get());
    OpenFilesService::init();
    FileChooserService::on_given = OpenFilesService::given;
    AppManagerService::onReset("com.freebsdx.notes", [] { DataHelper::reread("com.freebsdx.notes"); });
    AppManagerService::onReset("com.freebsdx.calendar", [] { DataHelper::reread("com.freebsdx.calendar"); });
    AppManagerService::onReset("com.freebsdx.contacts", [] { DataHelper::reread("com.freebsdx.contacts"); });
    AppManagerService::onReset("com.freebsdx.clock", [] { ClockService::init(); });
    AppManagerService::onReset("com.freebsdx.weather", [] { WeatherService::forget(); });
    AppManagerService::onReset("com.freebsdx.browser", [] { DataHelper::reread("com.freebsdx.browser"); });
    // Keyboard layout (com.freebsdx.Keymap) → XKB in the input path.
    KeymapService::init([in = input.get(), headless](const std::string& layout, const std::string& variant) {
        return in ? in->setKeymap(layout, variant) : headless;
    }, [](uint32_t delay_ms, uint32_t interval_ms) {
        g_key_repeat.setConfig({std::chrono::milliseconds(delay_ms), std::chrono::milliseconds(interval_ms)});
    });
    // Saved shortcut on/off switches (com.freebsdx.KeyboardShortcuts).
    KeyboardShortcutsService::init();
    (void)CrashReporterService::news();   // (those from before aren't news)
    // App time limits notify through the normal notification path.
    AppTimeLimitService::init([](const std::string& title, const std::string& message) {
        shared::NotificationPayload n{};
        n.timeout_ms_ = 8000;
        shared::personal::put(n.title_, title);
        shared::personal::put(n.message_, message);
        std::strncpy(n.app_name_, "Screen Time", sizeof(n.app_name_) - 1);
        NotificationService::post(n);
    }, [](const std::string& app_id) {
        // Close every window of the app, as Super+Q / the title-bar close does.
        std::vector<uint32_t> ids;
        for (const auto& [sid, c] : g_surface_clients)
            if (sid != 999 && sid != 998 && c && SecurityContextService::GetAppId(*c, sid) == app_id) ids.push_back(sid);
        for (uint32_t sid : ids) {
            RenderMessage close_msg{};
            close_msg.surface_id_ = sid;
            close_msg.status_ = RenderMessageStatus::SurfaceClosed;
            (void)g_surface_clients[sid]->sendSurely(
                {reinterpret_cast<const uint8_t*>(&close_msg), sizeof(close_msg)});
            window_stack.removeWindow(sid);
            windowLeft(sid);
        }
        LOG_INFO("AppTimeLimit: closed {} window(s) of {}", ids.size(), app_id);
        if (!ids.empty()) {
            RebuildAndBroadcastWindowList(&window_stack);
            g_scene_dirty = true;
        }
    });
    // Saved EQ → the audio mixer (com.freebsdx.AudioEq).
    AudioEqService::init([](const eq::Gains& g) { AudioService::getInstance().setEq(g); });
    // A TV plugged in or pulled out: its sound's name in the lists (Quick Settings, Settings).
    ScreensService::onMonitor([] { AudioService::getInstance().outputsRenamed(); });
    // Restore the saved auto-lock policy (com.freebsdx.ScreenLock).
    ScreenLockService::init();
    // Per-device pointer speed (com.freebsdx.InputDevice) + hot-plug re-list.
    InputDeviceService::init(
        [in = input.get()]() { return in ? in->listDevices() : std::vector<inputdev::DeviceInfo>{}; },
        [in = input.get()](uint32_t id, uint32_t sens, bool adaptive) {
            if (in) in->setDeviceOverride(id, sens, adaptive);
        });
    if (input) input->setOnDevicesChanged([] { InputDeviceService::notifyDevicesChanged(); });
    // Nor its sound card: audio mixed and clocked as ever, into /dev/null; no
    // notification sounds, the volume not the machine's. (A write to the real
    // card could hold up exit for seconds in the sound driver.)
    // Nor its backlight: a pretend one (keys, clients, idle dimming on it).
    // (A remote test is as quiet; the backlight is its screen's.)
    if (g_headless || HeadlessService::isRemoteTest()) {
        AudioService::getInstance().setSilent();
        mic::setSilent();
        NotifSoundService::setSilent();
    }
    // A headless run's test microphone: recordings played to whoever records (only
    // headless: a real desktop's microphone is never files).
    if (g_headless)
        if (const char* m = std::getenv("FBX_TEST_MIC"); m && *m) {
            std::vector<std::string> paths;
            for (std::string all = m; !all.empty();) {
                const size_t colon = all.find(':');
                paths.push_back(all.substr(0, colon));
                all = colon == std::string::npos ? std::string() : all.substr(colon + 1);
            }
            mic::setTestRecordings(paths);
        }
    if (g_headless) {
        BacklightService::setSilent();
        KbdBacklightService::setSilent();
    }
    BacklightService::init();
    KbdBacklightService::init();
    MonoAudioService::init();
    // Sleep (power menu): lock, a locked frame shown, then xsessiond suspends
    // as root. A headless run only says it would: the machine isn't its own.
    SleepService::init({
        .at_greeter = [] { return LoginService::isGreeterActive(); },
        .lock = [] { LockService::lock("before sleep"); },
        .redraw = [] { g_redraw_asked = true; },
        .secure_frames = [] { return g_secure_frames.load(); },
        .secure_now = [] { return g_last_shown_secure.load(); },
        .suspend = []() -> int {
            if (g_headless || HeadlessService::isRemoteTest()) {   // (nobody there to wake it)
                std::cout << "[Sleep] suspend (headless: not done)\n";
                return 0;
            }
            const int r = runPrivilegedOp(privops::kPowerSuspend, "3");
            if (r == kBrokerUnreachable) std::cerr << "[Sleep] xsessiond isn't running: can't sleep\n";
            return r;
        },
        .real = [] { return !(g_headless || HeadlessService::isRemoteTest()); },
    });
    // (Not a headless run's: the machine's lid isn't its screen.)
    // With a monitor there the desktop goes on on it, and only the laptop's screen is dark.
    static bool lid_shut = false, lid_followed = false;
    static std::function<void()> arrange_outputs;   // (set once there are outputs: below)
    static DrmDevice* const lid_drm = drm.get();
    static const auto follow_lid = [] {
        const lid::Wanted want = lid::wanted(lid_shut, lid_drm && lid_drm->hasMonitor());
        if (lid_drm && arrange_outputs && lid_drm->hasMonitor() && lid_shut != lid_followed) {
            fbx::event::info(lid_shut ? "Lid closed, with a monitor: the desktop goes on on that" : "Lid opened, with a monitor");
            lid_followed = lid_shut;
            ScreensService::changed();
        }
        if (want.closed == IdleService::lidClosed()) return;
        IdleService::setLid(want.closed);
        if (want.closed) PowerService::lidClosed();
    };
    if (input && !g_headless) input->setOnLid([](bool closed) {
        lid_shut = closed;
        follow_lid();
    });
    AirplaneModeService::init({
        .wifi = [] { return sysadmin::parseWlanIfaces(spawnArgvCapture({"ifconfig", "-l", "-u"})); },
        .set_wifi = [](const std::string& name, bool on) { return runPrivilegedOp(privops::kWlanState, name + (on ? ":1" : ":0")); },
        .bluetooth = [] { return BluetoothService::isOn(); },
        .set_bluetooth = [](bool on) { return BluetoothService::setOn(on); },
    });
    // Mic mute gates the input at the OSS mixer. (Not a test's: that's the machine's own.)
    MicMuteService::init([](bool muted) {
        if (!g_headless && !HeadlessService::isRemoteTest()) MicMuteService::applyToMixer(muted);
        mic::setMuted(muted);
    });
    bluetoothaudio::onVoiceButton([] { g_assistant_asked = true; g_redraw_asked = true; });   // (wakes the loop's next frame)
    NotifScheduleService::setExtraHold([] { return GameModeService::isOn(); });
    // Logout: tear down the desktop process group (xshell + its apps) but keep
    // the compositor + seat alive, end the login session, and return to the
    // greeter. Reuses the same pgroup-signal teardown as shutdown (fire-and-
    // forget — never blocks; see shutdown_children).
    SessionService::setSwitchUser([] {
        if (!g_own_session || !g_native_vt) {
            fbx::event::warn("Switch user: only a desktop xsessiond started can (xsessiond_desktop)");
            return;
        }
        if (g_switch_due) return;
        LockService::lock("switching user");
        g_switch_since = std::chrono::steady_clock::now();
        g_switch_due = true;
        g_redraw_asked = true;
    });
    SessionService::setInfo([](SessionService::InfoDone done) {
        if (!g_own_session || !g_native_vt) { done(false, 0); return; }
        // (Not on the seat's connection, which is the loop's: the loop waited 0.2 to 0.4 s
        // for the answer as the screen locked.)
        aside([done = std::move(done)] {
            const int32_t n = othersSignedInViaXsessiond();
            done(n >= 0, n < 0 ? 0u : static_cast<uint32_t>(n));
        });
    });
    SessionService::init([]() {
        FetchBroker::sessionEnds();
        if (g_own_session) {          // (xsessiond's: signing out ends this desktop)
            LoginService::endSession();
            g_exit_code = 0;
            if (g_loop) g_loop->stop();
            return;
        }
        g_shell_due.reset();
        g_shell_watch.end();
        g_shell_frozen.reset();
        if (g_session_group > 0) {
            std::cout << "[xserver] Logout: signalling desktop session (pgrp "
                      << g_session_group << ")...\n";
            kill(-g_session_group, SIGTERM);
            while (waitpid(-1, nullptr, WNOHANG) > 0) {}  // reap the already-dead
            g_shell_pid = g_session_group = -1;
        }
        LoginService::endSession();
        LoginService::spawnGreeter();
    });
    ClockService::init();
    NotificationService::init();
    KeychainService::init();
    MediaPlayerService::init();
    WeatherService::init();
    DiskService::init();
    FontManagerService::init();

    std::cout << "[xserver] Initializing Vulkan Compositor...\n" << std::flush;
    auto comp_res = VulkanCompositor::create();
    if (!comp_res && renderInSoftware()) {
        LOG_ERROR("The GPU can't be used: trying to render in software");
        comp_res = VulkanCompositor::create();
    }
    if (!comp_res && renderInSoftwareOfTheSystem()) {
        LOG_ERROR("None of the graphics drivers that were named can be used: trying the system's software rendering");
        comp_res = VulkanCompositor::create();
    }
    if (drm) (void)drm->forceEnableDisplay();
    if (comp_res && drm && !(*comp_res)->isSoftware() && !displayShowsFrames(*drm, **comp_res) && renderInSoftware()) {
        comp_res.value().reset();
        comp_res = VulkanCompositor::create();
    }
    if (!comp_res) {
        LOG_ERROR("Failed to init Vulkan Compositor.");
        return 1;
    }
    std::shared_ptr<VulkanCompositor> comp = std::move(comp_res.value());
    startReached("graphics ready");
    // Software rendering: the display can't show our buffers, so frames are copied to it.
    if (drm && comp->isSoftware()) {
        drm->setCopyScanout(true);
        LOG_INFO("No GPU: rendering in software, frames copied to the display");
    } else if (drm) {
        LOG_INFO("Rendering on the GPU, its frames shown as they are");
    }

    // Give ScreenshotService a back-pointer to the compositor for captureToShm().
    ScreenshotService::getInstance().setCompositor(comp.get(), &window_stack);
    CapturesService::setScreenshotHook([] { ScreenshotService::getInstance().captureFullScreen(); });

    // Give RemoteDesktopService a back-pointer to the compositor for screen capture.
    RemoteDesktopService::setCompositor(comp.get());
    RemoteDesktopService::setPointerQuery([] { return std::pair{cursor_x, cursor_y}; });
    RemoteDesktopService::setCursorQuery([] { return std::pair{g_cursor_shape, window_stack.getOutputScale(0) * g_cursor_size_factor}; });

    // Desktop wallpaper: the compositor draws the configured image as the
    // background below all windows. None until the user sets one: the clear colour
    // is the same dark blue the branding image was, without a full-screen texture.
    // Live changes arrive via com.freebsdx.Wallpaper/SetWallpaper.
    {
        std::string wp = ConfigService::get("wallpaper", "");
        uint32_t fit = 0;  // Cover by default
        try { fit = static_cast<uint32_t>(std::stoul(ConfigService::get("wallpaper.fit", "0"))); }
        catch (...) {}
        comp->setWallpaper(wp, fit);
    }

    DrmDevice* drm_ptr = drm.get();

    // Server-side scene changes (e.g. wallpaper reload) request a recomposite.
    XBusDispatcher::OnRedraw([]() { g_scene_dirty = true; });
    XBusDispatcher::OnCursorShape([drm_ptr](const std::shared_ptr<IpcSocket>& client, uint32_t shape) {
        // Only from the app whose window is under the pointer. An app's answer to a move
        // from just before the pointer left it came after the arrow was put back, and its
        // + (Image Viewer's) stayed over the taskbar, whose own arrow it had already asked for.
        const auto under = g_surface_clients.find(g_hover_surface);
        if (under == g_surface_clients.end() || under->second != client) return;
        if (drm_ptr) drm_ptr->setCursorShape(shape, window_stack.getOutputScale(0) * g_cursor_size_factor);
        g_cursor_shape = g_cursor_shape_asked = shape;  // keep the hover tracker in sync with client requests
        g_cursor_shape_ours = false;
    });
    // Apply persisted cursor size to the DRM cursor glyph (re-rasterise at the new
    // effective scale = output scale × user factor), live on change.
    // (Times the accessibility cursor size, below.)
    static float cursor_a11y = 1.0f;
    auto apply_cursor = [drm_ptr] {
        g_cursor_size_factor = cursor_a11y;
        if (drm_ptr) drm_ptr->setCursorShape(g_cursor_shape,
                                             window_stack.getOutputScale(0) * g_cursor_size_factor);
    };
    // The accessibility settings, applied: high contrast and the magnifier in the
    // renderer, the cursor size, the key filters, reduce motion; now and on change.
    A11ySettingsService::init([comp, apply_cursor](const shared::AccessibilitySettings& s) {
        comp->setHighContrast(s.high_contrast_ != 0);
        comp->setMagnifier(s.magnifier_ ? static_cast<float>(s.magnifier_scale_) / 100.0f : 1.0f);
        const float a11y = A11ySettingsService::cursorFactor(s.cursor_size_);
        if (a11y != cursor_a11y) { cursor_a11y = a11y; apply_cursor(); }
        g_reduce_motion = s.reduce_motion_ != 0;
        g_key_filters = {.sticky = s.sticky_keys_ != 0, .slow = s.slow_keys_ != 0, .bounce = s.bounce_keys_ != 0,
                         .delay = std::chrono::milliseconds(std::clamp(s.slow_keys_delay_ms_, 50u, 2000u))};
        g_scene_dirty = true;
    });
    // Colour pipeline: ColorFilter (colour-blindness/monochrome) and NightLight
    // (warm tint) both drive the single CRTC CTM, so compose them instead of
    // letting the last writer clobber the other. Each service updates its own
    // matrix; the product (night-light applied last, over the corrected image) is
    // pushed to the hardware. No-op if the CRTC lacks a CTM property.
    static std::array<double, 9> g_colorfilter_mat = {1,0,0, 0,1,0, 0,0,1};
    static std::array<double, 9> g_nightlight_mat  = {1,0,0, 0,1,0, 0,0,1};
    // Display colour profile (sRGB content → the display's gamut): applied
    // last of all, after the filter and the warm tint.
    static std::array<double, 9> g_profile_mat     = {1,0,0, 0,1,0, 0,0,1};
    static std::array<double, 9> g_dim_mat         = {1,0,0, 0,1,0, 0,0,1};
    auto apply_color_pipeline = [drm_ptr]() {
        if (!drm_ptr) return;
        auto mul = [](const std::array<double, 9>& a, const std::array<double, 9>& b) {
            std::array<double, 9> p{};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    p[r*3+c] = a[r*3+0]*b[0*3+c] + a[r*3+1]*b[1*3+c] + a[r*3+2]*b[2*3+c];
            return p;
        };
        // profile × night-light × filter: the filter acts first, the profile last.
        (void)drm_ptr->setColorMatrix(0, mul(mul(g_profile_mat, mul(g_nightlight_mat, g_colorfilter_mat)), g_dim_mat));
    };
    // Nobody at it: dimmed by the same matrix, then nothing drawn at all.
    IdleService::init({
        .set_phase = [comp, drm_ptr, apply_color_pipeline, l = loop.get()](idle::Phase p) {
            if (p != idle::Phase::Off) {     // (as often as ever, from the first key on)
                l->setInterval(kFrameTimer, kFrameMs);
                l->setInterval(kSeatTimer, kSeatMs);
            }
            // Power back up before anything's drawn (a flip to a display that's off fails).
            if (p != idle::Phase::Off && g_dpms_off) {
                if (drm_ptr) (void)drm_ptr->setDpms(true);
                g_dpms_off = false;
            }
            // The backlight follows (a real one: not a headless run's, which isn't ours).
            if (!HeadlessService::isHeadless())
                BacklightService::setIdle(p == idle::Phase::Dim   ? BacklightService::Idle::Dim
                                          : p == idle::Phase::Off ? BacklightService::Idle::Off
                                                                  : BacklightService::Idle::Active);
            // Dimmed by the picture too only where there's no backlight to dim.
            const double k = p == idle::Phase::Dim && !BacklightService::hasDevice() ? 0.35 : 1.0;
            if (g_dim_mat[0] != k) {
                g_dim_mat = {k,0,0, 0,k,0, 0,0,k};
                apply_color_pipeline();
            }
            comp->setBlank(p == idle::Phase::Off);
            static bool dark = false;
            if (drm_ptr && dark != (p == idle::Phase::Off)) {
                if (p == idle::Phase::Off) drm_ptr->hideCursorAll();
                else drm_ptr->showCursorAll();
            }
            dark = p == idle::Phase::Off;
            g_scene_dirty = g_show_whole = true;
        },
        .held = [] { return WakeLockService::isActive() || GameModeService::isOn(); },
        .at_greeter = [] { return LoginService::isGreeterActive(); },
        // (Files that wait for an answer aren't being copied.)
        .working = [] {
            return MediaPlayerService::playing() || (FilesService::busy() && !FilesService::asking()) || AtWork::any() ||
                   FetchBroker::downloading() || InstallService::going();
        },
    });
    // (Starts the backlight worker now, so it knows whether there's one by the first dim.)
    if (!HeadlessService::isHeadless()) BacklightService::setIdle(BacklightService::Idle::Active);
    // (A lid shut at start is read once the login screen is up: see below.)
    ColorFilterService::init([apply_color_pipeline](const std::array<double, 9>& m) {
        g_colorfilter_mat = m;
        apply_color_pipeline();
    });
    NightLightService::init([apply_color_pipeline](const std::array<double, 9>& m) {
        g_nightlight_mat = m;
        apply_color_pipeline();
    });
    ColorProfileService::init([apply_color_pipeline](const std::array<double, 9>& m) {
        g_profile_mat = m;
        apply_color_pipeline();
    });

    if (drm) {
        // Create per-output Vulkan render targets for outputs beyond the primary.
        // Output 0 is already created at 1920x1080 by VulkanCompositor::init();
        // re-create it now at the actual native resolution.
        (void)comp->createTarget(0, screen_w, screen_h);
        for (size_t i = 1; i < drm->outputs().size(); ++i) {
            const auto& out = drm->outputs()[i];
            (void)comp->createTarget(i, out.mode.width_, out.mode.height_);
        }

        // Publish output geometry to the window manager and display broker.
        // Logical dimensions = physical / scale (scale defaults to 1.0 unless already set).
        {
            std::vector<OutputInfo> layout;
            float x_logical = 0.0f;
            for (const auto& out : drm->outputs()) {
                float pw = static_cast<float>(out.mode.width_);
                float ph = static_cast<float>(out.mode.height_);
                float sc = 1.0f; // default; Settings app can override via SetOutputScale
                OutputInfo oi{};
                oi.monitor_     = drm_ptr->monitorKey(layout.size());
                oi.phys_width_  = pw;
                oi.phys_height_ = ph;
                oi.scale_       = sc;
                oi.width_       = pw / sc;
                oi.height_      = ph / sc;
                oi.x_offset_    = x_logical;
                layout.push_back(oi);
                x_logical += oi.width_;
            }
            // Probe VRR capability per output and store in the layout.
            for (size_t i = 0; i < layout.size(); ++i) {
                bool capable = drm->isVrrCapable(i);
                layout[i].vrr_capable_ = capable;
                if (capable) {
                    // Auto-enable VRR on every capable output at startup.
                    auto res = drm->setVrrEnabled(i, true);
                    layout[i].vrr_enabled_ = res.has_value();
                    if (res) {
                        std::cout << "[xserver] VRR auto-enabled on output " << i << "\n";
                    }
                }
                window_stack.setVrrCapable(i, layout[i].vrr_capable_);
                window_stack.setVrrEnabled(i, layout[i].vrr_enabled_);
            }

            // Probe HDR capability per output.
            for (size_t i = 0; i < layout.size(); ++i) {
                bool hdr_capable = drm->isHdrCapable(i);
                layout[i].hdr_capable_ = hdr_capable;
                window_stack.setHdrCapable(i, hdr_capable);
                // HDR is NOT auto-enabled at startup — user must enable via Settings.
                if (hdr_capable) {
                    std::cout << "[xserver] HDR capable on output " << i << "\n";
                }
            }

            window_stack.setOutputLayout(layout);
            DisplayService::setOutputs(layout);
            if (handed_pointer && handed_pointer->output < layout.size()) {
                const OutputInfo& on = window_stack.outputLayout()[handed_pointer->output];
                const float scale = on.scale_ > 0.0f ? on.scale_ : 1.0f;
                // (The plane's corner; the arrow's tip, its hot spot, a little in from it.)
                constexpr int32_t tip = DrmDevice::kArrowTip;
                std::tie(cursor_x, cursor_y) = window_stack.keepPointer(on.x_offset_ + static_cast<float>(handed_pointer->x + tip) / scale,
                                                                        static_cast<float>(handed_pointer->y + tip) / scale);
                std::cout << "[xserver] The pointer goes on from where it was: " << cursor_x << "," << cursor_y << "\n";
            }
        }


        // The primary screen's refresh rate: its own rates, and a modeset to one.
        RefreshRateService::init({
            .rates = [drm_ptr] { return drm_ptr->refreshRates(0); },
            .current = [drm_ptr] { return drm_ptr->outputs().empty() ? 0u : drm_ptr->outputs()[0].mode.refresh_rate_; },
            .apply = [drm_ptr](uint32_t hz) { return drm_ptr->setRefreshRate(0, hz).has_value(); },
        });

        // Upload the hardware cursor scaled to the primary output's DPI.
        (void)drm->initCursor(window_stack.getOutputScale(0) * g_cursor_size_factor);

        // Wire up DRM page-flip timestamps → wp_presentation feedback.
        drm->setFlipCallback([drm_ptr](uint32_t crtc_id, uint32_t seq,
                                        uint32_t tv_sec, uint32_t tv_usec) {
            uint32_t refresh_ns = 16666667u; // default: 60 Hz
            for (const auto& out : drm_ptr->outputs()) {
                if (out.crtc_id == crtc_id && out.mode.refresh_rate_ > 0) {
                    refresh_ns = 1000000000u / out.mode.refresh_rate_;
                    break;
                }
            }
            shared::PresentFeedback fb{};
            fb.tv_sec_lo_  = tv_sec;
            fb.tv_nsec_    = tv_usec * 1000u;
            fb.refresh_ns_ = refresh_ns;
            fb.seq_lo_     = seq;
            SendPresentFeedback(fb);
        });
    }

    // Headless mode — set up a single synthetic output and init HeadlessService.
    // DRM was skipped above (virtual_boot=true), so we configure the window
    // manager and display broker here with the virtual resolution.
    if (headless) {
        // Recreate output-0 target at the requested headless resolution.
        // (VulkanCompositor::create() defaults to 1920×1080; this corrects it
        // when --headless-size specifies something different.)
        (void)comp->createTarget(0, screen_w, screen_h);

        OutputInfo oi{};
        oi.phys_width_  = oi.width_  = static_cast<float>(screen_w);
        oi.phys_height_ = oi.height_ = static_cast<float>(screen_h);
        oi.scale_       = 1.0f;
        oi.x_offset_    = 0.0f;
        window_stack.setScreenSize(static_cast<float>(screen_w),
                                   static_cast<float>(screen_h));
        window_stack.setOutputLayout({oi});
        DisplayService::setOutputs({oi});
        startTestScreens(*comp, *loop, screen_w, screen_h);
        // (FBX_TEST_REFRESH="60 144": a screen with these rates, for the tests; at the first of them.)
        if (const char* test = std::getenv("FBX_TEST_REFRESH")) {
            static std::vector<uint32_t> rates;
            std::istringstream in(test);
            for (uint32_t hz; in >> hz;) rates.push_back(hz);
            static uint32_t now = rates.empty() ? 0 : rates.front();
            RefreshRateService::init({.rates = [] { return rates; }, .current = [] { return now; },
                                      .apply = [](uint32_t hz) { now = hz; return true; }});
        }
        if (headless_scale_pct != 100)
            DisplayService::applyOutputScale(&window_stack, 0, static_cast<float>(headless_scale_pct) / 100.0f);

        HeadlessService::init(comp.get(), screen_w, screen_h);
        // Let the test harness read the live cursor position (GetPointer) and the
        // decided cursor shape (GetCursorShape) — both observable without DRM.
        HeadlessService::setPointerQuery([]() {
            return std::pair{cursor_x, cursor_y};
        });
        HeadlessService::setCursorShapeQuery([]() { return g_cursor_shape; });
        LOG_INFO("Headless mode active: virtual output {}×{} (no DRM/KMS)",
                 screen_w, screen_h);
    }

    if (HeadlessService::isRemoteTest() && !headless) {
        HeadlessService::initRemoteTest(comp.get(), screen_w, screen_h);
        HeadlessService::setPointerQuery([]() { return std::pair{cursor_x, cursor_y}; });
        HeadlessService::setCursorShapeQuery([]() { return g_cursor_shape; });
    }
    SticksService::init();   // (once it's known whether this is a headless desktop)
    // (And this: a headless test's is on its own port, on this computer alone. Started before
    // that was known, a test's desktop listened at 5900 on the network.)
    RemoteDesktopService::restore();

    // DRM hot-plug monitor: listens for connector add/remove events via udev.
    struct udev* udev_ctx = udev_new();
    std::unique_ptr<UdevMonitor> drm_hotplug_monitor;

    if (udev_ctx && drm_ptr) {
        arrange_outputs = [comp, drm_ptr]() noexcept {
                std::cout << "[xserver] Rescanning DRM outputs...\n" << std::flush;

                // Rebuild connector → CRTC → plane assignments
                (void)drm_ptr->rescan();
                const auto& new_outputs = drm_ptr->outputs();

                // Drop compositor targets for outputs that no longer exist
                comp->trimOutputs(new_outputs.size());

                // Enable all current outputs (modeset for new ones; refresh for existing)
                (void)drm_ptr->forceEnableDisplay();

                // (Re-)create Vulkan render targets at each output's native resolution
                for (size_t i = 0; i < new_outputs.size(); ++i) {
                    (void)comp->createTarget(i,
                        new_outputs[i].mode.width_, new_outputs[i].mode.height_);
                }

                // Release stale DRM framebuffer objects — they're detached from
                // CRTCs by the forceEnableDisplay() modeset above, so drmModeRmFB
                // is now safe. New fb_ids are created on the next render frame.
                releaseFbCache(drm_ptr);
                g_show_whole = true;

                // Rebuild window manager and display broker output layout.
                // setOutputLayout preserves existing per-output scale factors.
                {
                    std::vector<OutputInfo> layout;
                    float x_logical = 0.0f;
                    for (const auto& out : new_outputs) {
                        float pw = static_cast<float>(out.mode.width_);
                        float ph = static_cast<float>(out.mode.height_);
                        OutputInfo oi{};
                        oi.monitor_     = drm_ptr->monitorKey(layout.size());
                        oi.phys_width_  = pw;
                        oi.phys_height_ = ph;
                        oi.scale_       = 1.0f; // preserved by setOutputLayout if already set
                        oi.width_       = pw;
                        oi.height_      = ph;
                        oi.x_offset_    = x_logical;
                        layout.push_back(oi);
                        x_logical += pw; // will be corrected by setOutputLayout after scale preservation
                    }
                    // Re-probe VRR capability after hot-plug (new display may differ).
                    for (size_t i = 0; i < layout.size(); ++i) {
                        bool capable = drm_ptr->isVrrCapable(i);
                        layout[i].vrr_capable_ = capable;
                        if (capable) {
                            auto res = drm_ptr->setVrrEnabled(i, true);
                            layout[i].vrr_enabled_ = res.has_value();
                        }
                        window_stack.setVrrCapable(i, layout[i].vrr_capable_);
                        window_stack.setVrrEnabled(i, layout[i].vrr_enabled_);
                    }

                    // Re-probe HDR capability after hot-plug.
                    for (size_t i = 0; i < layout.size(); ++i) {
                        bool hdr_capable = drm_ptr->isHdrCapable(i);
                        layout[i].hdr_capable_ = hdr_capable;
                        window_stack.setHdrCapable(i, hdr_capable);
                    }

                    // (The same on both: one screen to the desktop, shown twice.)
                    if (g_screens.same && layout.size() > 1) layout.resize(1);
                    putScreens(layout, g_screens.second_left);
                }

                // Re-upload cursor image — new CRTCs need it after modeset.
                if (!comp || !comp->isGpuCursorEnabled())
                    (void)drm_ptr->initCursor(window_stack.getOutputScale(0) * g_cursor_size_factor);

                std::cout << "[xserver] Rescan complete: "
                          << new_outputs.size() << " output(s) active.\n" << std::flush;
        };
        static const auto known = [drm_ptr](bool of_monitor) -> std::optional<size_t> {
            // (A computer without a screen of its own: the first of its monitors stands for it.)
            if (!drm_ptr->panelSize().first) return of_monitor || drm_ptr->outputs().empty() ? std::nullopt : std::optional<size_t>{0};
            for (size_t i = 0; i < drm_ptr->outputs().size(); ++i)
                if (drm_ptr->isMonitor(i) == of_monitor) return i;
            return std::nullopt;
        };
        ScreensService::init({
            .monitor = [drm_ptr] { return drm_ptr->panelSize().first ? drm_ptr->monitor().key : 0; },  // (a computer without a screen of its own: nothing to choose)
            .name = [drm_ptr] { return drm_ptr->monitor().name; },
            .size = [drm_ptr](bool of_monitor) -> ScreensService::Size {
                if (const auto at = known(of_monitor)) return {drm_ptr->outputs()[*at].mode.width_, drm_ptr->outputs()[*at].mode.height_};
                if (of_monitor) return {drm_ptr->monitor().width, drm_ptr->monitor().height};
                return {drm_ptr->panelSize().first, drm_ptr->panelSize().second};
            },
            .can_same = [drm_ptr] { return drm_ptr->monitor().has_panels_size; },
            .lid_shut = [] { return lid_shut; },
            .use = [drm_ptr](const screens::Use& how) {
                // As they're lit already, with no monitor come or gone since: left alone. At
                // every start the saved choice came, the same as what was just lit, and both
                // screens were lit again: they blinked, and the desktop's icons went.
                if (how == g_screens && !g_screens_stale && !drm_ptr->outputs().empty()) return true;
                g_screens = how;
                g_screens_stale = false;
                drm_ptr->use(how);
                arrange_outputs();
                return !drm_ptr->outputs().empty();
            },
            .scale = [](bool of_monitor, float scale) {
                const auto at = known(of_monitor);
                if (at && *at < window_stack.outputLayout().size()) DisplayService::applyOutputScale(&window_stack, *at, scale);
            },
            .modes = [drm_ptr] {
                std::vector<fbx::shared::ScreenMode> all;
                for (const auto& m : drm_ptr->monitorModes())
                    all.push_back({static_cast<uint16_t>(m.width), static_cast<uint16_t>(m.height), static_cast<uint16_t>(m.hz)});
                return all;
            },
            .preferred = [drm_ptr] {
                const auto p = drm_ptr->monitorPreferred();
                return fbx::shared::ScreenMode{static_cast<uint16_t>(p.width), static_cast<uint16_t>(p.height), static_cast<uint16_t>(p.hz)};
            },
            .mode = [drm_ptr]() -> fbx::shared::ScreenMode {
                for (const auto& out : drm_ptr->outputs())
                    if (out.connector_id == drm_ptr->monitor().connector && out.active)
                        return {static_cast<uint16_t>(out.mode.width_), static_cast<uint16_t>(out.mode.height_), static_cast<uint16_t>(out.mode.refresh_rate_)};
                return {};
            },
            .relight = [] {
                g_screens_stale = true;                  // (lit again whatever's chosen)
                arrange_outputs();
                g_screens_stale = false;
            },
        });
        auto mon_res = UdevMonitor::create(udev_ctx, "drm", []() noexcept {
            const bool had = lid_drm->hasMonitor();
            (void)lid_drm->rescan();                     // (which monitor it is, before how it's used)
            g_screens_stale = true;                      // (arranged again, whatever's chosen)
            ScreensService::changed();
            if (lid_drm->hasMonitor() != had) fbx::event::info(had ? "A monitor was pulled out" : "A monitor was plugged in");
            follow_lid();
            (void)IdleService::noteInput("a monitor");   // (the displays are on again now, whatever they were)
        });

        if (mon_res) {
            drm_hotplug_monitor = std::move(mon_res.value());
            UdevMonitor* mon_ptr = drm_hotplug_monitor.get();
            (void)loop->addFd(drm_hotplug_monitor->getFd(),
                [mon_ptr]() { mon_ptr->dispatch(); });
            std::cout << "[xserver] DRM hot-plug monitor active.\n" << std::flush;
        } else {
            std::cerr << "[xserver] Warning: DRM hot-plug monitor unavailable.\n";
        }
    }

    // SOCK_SEQPACKET (not STREAM): preserve message boundaries so the compositor's
    // one-message-per-read receive path can't coalesce/desync under burst traffic
    // (see IpcSocket::connect). Accepted client fds inherit this type. All clients
    // must connect with SOCK_SEQPACKET to match.
    UniqueFd master_fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    if (!master_fd) {
        LOG_ERROR("Failed to create IPC socket: {}", strerror(errno));
        return 1;
    }

    struct sockaddr_un m_addr{}; m_addr.sun_family = AF_UNIX;
    strncpy(m_addr.sun_path, kSocketPath, sizeof(m_addr.sun_path)-1);
    // (Checked at the start: nothing was there, or a dead one, removed. One that's appeared
    // since is another's: bind fails, and it's left alone.)
    if (bind(master_fd.get(), (struct sockaddr*)&m_addr, sizeof(m_addr)) != 0) {
        LOG_ERROR("Failed to bind IPC socket to {}: {}", kSocketPath, strerror(errno));
        return 1;
    }
    g_socket_mine = socketclaim::identify(kSocketPath);

    if (listen(master_fd.get(), 5) != 0) {
        LOG_ERROR("Failed to listen on IPC socket: {}", strerror(errno));
        return 1;
    }

    chmod(kSocketPath, 0666);
    std::cout << "[xserver] IPC Socket LISTENING at " << kSocketPath << "\n" << std::flush;

    // xfetch does network fetches for sandboxed apps (com.freebsdx.Fetch). It
    // registers itself (checked by executable) and exits when this socket
    // closes. The copy next to this binary wins, so out-asan/ runs its own.
    {
        const std::string& own = peer::ownDirectory();
        // A headless session's log is its own, next to its socket: it wrote the live
        // desktop's /tmp/xfetch.log (as its audio once played on the real speakers).
        const std::string fetch_log = g_headless ? std::string(kSocketPath) + ".xfetch.log" : "/tmp/xfetch.log";
        pid_t fetch_pid = spawn::start(
            spawn::firstExecutable({own + "xfetch", "/usr/local/bin/xfetch"}), "xfetch", {},
            {.env = {{"XBUS_SOCKET", kSocketPath}}, .stdout_path = fetch_log});
        if (fetch_pid < 0)
            std::cerr << "[xserver] xfetch not found: sandboxed apps have no network\n";

        // Wayland apps connect to wayland-0, which the shell names in their
        // environment, in a folder only this user can reach.
        if (!std::getenv("XDG_RUNTIME_DIR")) {
            const std::string dir = "/tmp/fbx-runtime-" + std::to_string(::getuid());
            ::mkdir(dir.c_str(), 0700);
            ::setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
        }
        pid_t bridge_pid = spawn::start(
            spawn::firstExecutable({own + "xwayland-bridge", "/usr/local/bin/xwayland-bridge"}),
            "xwayland-bridge", {},
            {.env = {{"XBUS_SOCKET", kSocketPath}, {"XDG_RUNTIME_DIR", std::getenv("XDG_RUNTIME_DIR")}},
             .stdout_path = g_headless ? std::string(kSocketPath) + ".bridge.log" : "/tmp/xwayland-bridge.log"});   // (as xfetch's)
        if (bridge_pid < 0)
            std::cerr << "[xserver] xwayland-bridge not found: Wayland apps can't run\n";
    }
    
    // The context the event loop's parts work in (compositor_loop.h).
    CompositorContext ctx{.loop = loop, .comp = comp, .drm_ptr = drm_ptr, .seat = seat.get(),
                          .input = input.get(), .screen_w = screen_w, .screen_h = screen_h,
                          .headless = headless, .master_fd = master_fd.get()};
    // Frames shown (compositor_frames.cc).
    if (drm_ptr) (void)loop->addFd(drm_ptr->fd(), [&ctx]() { displayEvent(ctx); });
    // Clients connecting (compositor_clients.cc).
    (void)loop->addFd(master_fd.get(), [&ctx]() { acceptClient(ctx); });

    ctx.last_cursor_x = cursor_x;
    ctx.last_cursor_y = cursor_y;

    // Notifications put off, and the end of quiet time (timer id=2)
    (void)loop->addTimer(2, 5000, []() {
        DoNotDisturbService::tick();
        FocusModeService::tick();
        NotificationService::tick();
        for (const std::string& path : DownloadsService::finished()) {
            shared::NotificationPayload p{};
            shared::personal::put(p.title_, xkit::tr("Download finished"));
            shared::personal::put(p.message_, path.substr(path.rfind('/') + 1));
            shared::personal::put(p.app_name_, "Downloads");
            NotificationService::post(p, "file", path);
        }
    });

    // Poll AC/battery state every 30 seconds (timer id=3) and broadcast
    // PowerChanged to all clients if the AC↔battery state changed; the battery
    // nearly empty is acted on there too. (Every second in a test with a made-up
    // battery, FBX_TEST_BATTERY.)
    const bool test_battery = g_headless && std::getenv("FBX_TEST_BATTERY");
    // (Plugged in or out, devd says at once: not in a test, whose battery is made up.)
    if (!g_headless) PowerService::watchCharger(*loop);
    (void)loop->addTimer(3, test_battery ? 1000 : 30000, [&loop = *loop]() {
        if (!g_headless) PowerService::watchCharger(loop);
        PowerService::pollAndBroadcast();
        NightLightService::tick();
    });

    // App limits and old caches, every 10 seconds (timer id=4).
    (void)loop->addTimer(4, 10000, []() {
        OptStorageService::poll();   // ≤ hourly: old-cache measurement / cleanup
        // (Tests: only with a made-up disk, FBX_TEST_ROOM, the bytes left on it.)
        if (const char* pretend = g_headless ? std::getenv("FBX_TEST_ROOM") : nullptr; pretend || !g_headless) OptStorageService::watchRoom(pretend);
        // App time limits: credit 10 s to the app in the foreground (not the
        // shell or lock screen, and not while locked).
        if (!LockService::isLocked() && focused_surface != 999u && focused_surface != 998u) {
            auto it = g_surface_clients.find(focused_surface);
            if (it != g_surface_clients.end() && it->second)
                AppTimeLimitService::tick(SecurityContextService::GetAppId(*it->second, focused_surface), 10);
        }
    });

    // Alarms, calendar reminders and delayed screenshots, every second (timer id=5).
    (void)loop->addTimer(5, 1000, []() {
        IdleService::tick();
        LockService::tick();
        tend_shell();
        ClockService::tick();
        RefreshRateService::poll();     // one nobody kept goes back
        ScreensService::poll();
        DataHelper::tick();
        OpenFilesService::tick();
        PrintService::poll();           // how printing went
        NotificationService::sayTold(); // what couldn't be done
    });

    // Where drawing can be left to the GPU, a frame is shown once it has been drawn, and
    // everything else goes on meanwhile.
    if (drm_ptr && !HeadlessService::isHeadless() && shared::gpuKeepsOrder() && comp->deferFrames()) {
        (void)loop->addFd(comp->frameFd(), [comp, drm_ptr, &ctx]() {
            const auto done = comp->takeFrame();
            if (!done) return gpuStopped();
            g_releases.frameDone();   // nothing in flight reads what was switched off
            sendReleases();
            if (!*done || !g_seat_active || g_dpms_off) {
                g_scene_dirty = true;
                return;
            }
            bool nothing_new = false;
            showFrames(ctx, std::min(drm_ptr->outputs().size(), comp->outputCount()), nothing_new);
        });
        LOG_INFO("Nothing waits for the GPU to draw");
    }

    // The frame loop (compositor_frames.cc), every 16 ms: composites and shows a
    // frame when something changed, and feeds in injected input.
    (void)loop->addTimer(kFrameTimer, kFrameMs, [&ctx, l = loop.get()]() {
        FlushUnsentToClients();   // (a message the kernel took part of: the rest, if there's room)
        swapsOverdue();
        endsOverdue();
        tabAsksOverdue();
        typeHeldKeys(ctx);
        renderTick(ctx);
        switchUserTick();
        // Dark for two seconds: what there was to draw is drawn, and nobody sees more.
        // (83 times a second all night, at the sign-in screen, for nothing.)
        static int dark_ticks = 0;
        dark_ticks = IdleService::phase() == idle::Phase::Off ? dark_ticks + 1 : 0;
        if (dark_ticks == 2000 / kFrameMs) {
            l->setInterval(kFrameTimer, kDarkFrameMs);
            l->setInterval(kSeatTimer, kDarkSeatMs);
        }
    });

    if (input) {
        (void)loop->addFd(input->getFd(), [&]() {
            auto msgs_res = input->dispatch();
            if (msgs_res) {
                const uint32_t focused_before = focused_surface;
                for (auto& msg : msgs_res.value()) {
                    handleInput(ctx, msg);
                }
                if (msgs_res.value().empty()) return;
                // A pointer that only moves changes nothing we draw: the display's own
                // cursor moves by itself, and an app that reacts sends a frame. (Drawn
                // by a CPU, a screenful per mouse event was all it got done.)
                const bool only_moved = std::ranges::all_of(msgs_res.value(), [](const auto& m) {
                    return m.type_ == InputEventType::MouseMove; });
                const bool we_draw_it = !drm_ptr || comp->isGpuCursorEnabled() ||
                    GetDnDState().active || window_stack.isDragging() ||
                    std::ranges::any_of(window_stack.getWindows(), &Window::is_resizing_);
                if (!only_moved || we_draw_it || focused_surface != focused_before)
                    g_scene_dirty = true;
            }
        });
    }

    // Hanja: the dictionary, installed or in the source tree; and where a field's
    // window is, to put the list of choices beside its caret.
    {
        const std::string installed = peer::ownDirectory() + "../share/freebsdx/hanja.txt";
        ImeService::setDictionary(fsn::exists(installed) ? installed
                                  : fsn::exists("core/xserver/data/hanja.txt") ? "core/xserver/data/hanja.txt" : "../core/xserver/data/hanja.txt");
        static uint32_t typed_into = 0;   // the window the list was opened for
        ImeService::setRefocus([] {
            if (focused_surface == 999u && g_surface_clients.contains(typed_into)) focused_surface = typed_into;
        });
        ImeService::setTarget([]() -> std::shared_ptr<IpcSocket> {
            const uint32_t id = focused_surface == 999u ? g_focus_before_grab : focused_surface;
            const auto f = id ? g_surface_clients.find(id) : g_surface_clients.end();
            return f == g_surface_clients.end() || id == 999u ? nullptr : f->second;
        });
        ImeService::setOrigin([](const IpcSocket* c) {
            uint32_t id = focused_surface;
            if (auto f = g_surface_clients.find(id); f == g_surface_clients.end() || f->second.get() != c)
                for (const auto& [sid, client] : g_surface_clients) if (client.get() == c) id = sid;
            typed_into = id;
            const auto o = window_stack.windowOrigin(id);
            return std::pair{o.x_, o.y_};
        });
    }

    // App bundles. Installed: the system's in <prefix>/share/freebsdx/apps
    // (root-owned, read-only) and the user's own, which AppManager installs
    // into, in ~/.local/share/freebsdx/apps. From a build folder: the source
    // tree's apps/ (startx starts it from the tree's root), where
    // AppManager installs too.
    {
        // (From a build folder too, the person's apps are their own folder's, never the
        // tree's apps/: uninstalling one there must not delete a system app's source.)
        const std::string& own = peer::ownDirectory();
        const std::string sys = own.empty() ? std::string() : own + "../share/freebsdx/apps";
        const std::string user = fbx::shared::appdata::dataRoot() + "/apps";
        // (Which app opens what is read beside the rest of the start: nothing asks before
        // the sign-in screen is up, and reading every manifest from a cold disk held it back.)
        if (!sys.empty() && fsn::exists(sys)) {
            MimeService::loadInBackground({sys, user});
            setSystemAppsDir(sys);
        } else {
            const std::string tree = fsn::exists("./apps") ? "./apps" : "../apps";
            MimeService::loadInBackground({tree, user});
            setSystemAppsDir(tree);
        }
        AppManagerService::setAppsDir(user);
    }

    // In headless mode clients (tests, CI tools) connect directly;
    // no login greeter or shell should be spawned automatically.
    if ((enable_input || virtual_boot) && (!headless || with_shell)) {
        LoginService::setShellSpawner(spawn_shell);
        if (skip_greeter) {
            // Dev/testing: bypass login and boot straight to the desktop.
            std::cout << "[xserver] Skipping login greeter (boot straight to xshell).\n" << std::flush;
            spawn_shell();
        } else {
            LoginService::spawnGreeter();
        }
    } else if (headless && sign_in_only) LoginService::decidePage();
    // Started with the lid closed: dark from the start (libinput reports changes only).
    // Read only now, with the login screen up: read before it, nobody was "at the login
    // screen" yet, so a lid shut (or misread) as the desktop started locked the screen,
    // and the lock screen sat over the login screen, taking the password typed there.
    // Not a headless run's business: the lid isn't its screen.
    if (!g_headless) {
        lid_shut = lid::closed().value_or(false);
        follow_lid();
    }

    // ── Game controllers ──────────────────────────────────────────────────
    // Opened by the seat, as the keyboard is, and looked for every other second: one may be
    // plugged in at any time. To the window with the keyboard. (Not a test's: the machine's.)
    std::map<int, int> pad_devices;                  // file → the seat's number for it
    std::unique_ptr<GamepadManager> pads;
    const auto to_player = [](const std::vector<shared::InputMessage>& all) {
        if (LoginService::isGreeterActive() || LockService::isLocked()) return;
        const auto client = g_surface_clients.find(focused_surface);
        for (const auto& m : all) {
            // (Playing is using the computer. A stick's trembling at rest isn't.)
            if (std::abs(m.value_b_) > (m.type_ == shared::InputEventType::GamepadButton ? 0 : 300)) (void)IdleService::noteInput("a game controller");
            if (client != g_surface_clients.end()) (void)client->second->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        }
    };
    const auto pads_changed = [] {                   // Settings asks for the list again
        shared::XBusMessage b{};
        std::strncpy(b.service_name_, "com.freebsdx.GameController", sizeof(b.service_name_) - 1);
        b.opcode_ = static_cast<uint32_t>(shared::GameControllerOpcode::ControllerChanged);
        BroadcastXBusMessage(b);
    };
    const auto drop_pad = [&pads, &to_player, &pads_changed, lp = loop.get()](int fd) {
        lp->removeFd(fd);
        to_player(pads->drop(fd));
        pads_changed();
    };
    const auto look_for_pads = [&pads, &to_player, &drop_pad, &pads_changed, lp = loop.get()] {
        if (!pads || !g_seat_active) return;
        const auto fresh = pads->look();
        if (!fresh.empty()) pads_changed();
        for (const int fd : fresh)
            (void)lp->addFd(fd, [&pads, &to_player, &drop_pad, fd] {
                const auto got = pads->read(fd);
                to_player(got.messages);
                if (got.gone) drop_pad(fd);
            });
    };
    if (input && seat) {
        pads = std::make_unique<GamepadManager>(GamepadManager::Hooks{
            GamepadManager::plugged,
            [&pad_devices, s = seat.get()](int n) {
                auto got = s->openDevice("/dev/input/event" + std::to_string(n));
                if (!got) return -1;
                const int fd = got->fd_.release();
                pad_devices[fd] = got->device_id_;
                return fd;
            },
            [&pad_devices, s = seat.get()](int fd) {
                if (const auto it = pad_devices.find(fd); it != pad_devices.end()) {
                    (void)s->closeDevice(it->second);    // (its file too)
                    pad_devices.erase(it);
                }
            }});
        look_for_pads();
        (void)loop->addTimer(8, 2000, look_for_pads);
    }

    // Silence the console tty so physical keystrokes go only to the compositor
    // (via evdev), not also to the shell on this VT. Real seat only. Restored in
    // teardown. See grabConsoleKeyboard().
    if (!headless && !g_native_vt) grabConsoleKeyboard();

    // Native seat: the full VT-switch reactions, now that DRM and input exist.
    // Away: stop drawing (the render timer checks g_seat_active) and close input
    // — xsessiond revokes it anyway — before the DisableAck lets master go.
    // Back: the console used the display meanwhile, so set the mode again, then
    // cursor, colour pipeline, input, and a full repaint.
    if (g_native_vt) {
        // Back in front because its owner signed in again at the sign-in screen
        // (xsessiond checked the password there): no second password here.
        g_native_vt->setOnFront([] {
            SessionService::setBehind(false);
            AudioService::getInstance().setBehind(false);
            (void)IdleService::noteInput("back in front");
            LockService::unlock("signed in again at the sign-in screen");
            fbx::event::info("Back in front: signed in again at the sign-in screen");
            g_scene_dirty = g_show_whole = true;
        });
        g_native_vt->setActivationHandlers(
            [&input, &pads, &drop_pad]() {
                if (pads) for (const int fd : pads->fds()) drop_pad(fd);   // (the seat takes them back; found again after)
                g_seat_active = false;
                g_key_repeat.stop();   // its release goes to the other VT
                if (input) input->suspend();
                LOG_INFO("[seat] switched away — GPU quiet, input closed");
                fbx::event::info("Switched away from the desktop (another console, or going to sleep)");
            },
            [&input, drm_ptr, apply_color_pipeline, lp = loop.get()]() {
                g_seat_active = true;
                g_flips.forget();   // a flip in flight when master went never completes
                // Coming back counts as activity: a dark display wakes (DPMS on)
                // instead of showing what the console left on it.
                if (const auto wake = SleepService::takeWake(); wake && wake->slept) {
                    fbx::event::info("Woke from sleep (asleep about " + std::to_string(wake->asleep / 60) + " min "
                                     + std::to_string(wake->asleep % 60) + " s)");
                } else if (wake) {
                    // The kernel backed out (a driver refused): it said "resumed" all the
                    // same, and the computer was on the whole time, lid shut or not.
                    const std::string why = wake->why.empty() ? std::string("no reason given") : wake->why;
                    fbx::event::warn("Didn't sleep: the kernel refused (" + why + ")");
                    shared::NotificationPayload n{};
                    n.timeout_ms_ = 15000;
                    shared::personal::put(n.title_, xkit::tr("This computer didn't sleep"));
                    shared::personal::put(n.message_, xkit::trf("It stayed on, using the battery. The kernel said: {0}", {why}));
                    std::strncpy(n.app_name_, "System", sizeof(n.app_name_) - 1);
                    NotificationService::post(n);
                } else {
                    fbx::event::info("Back on the desktop's console");
                }
                // The lid may have been opened (or shut) meanwhile, with nobody told:
                // while it's thought shut, every key and touch is ignored.
                if (!g_headless) {   // (not a test's: the machine's lid)
                    lid_shut = lid::closed().value_or(false);
                    follow_lid();
                }
                (void)IdleService::noteInput("coming back to this VT");
                if (drm_ptr) {
                    (void)drm_ptr->forceEnableDisplay();
                    drm_ptr->showCursorAll();
                    apply_color_pipeline();
                }
                if (input) input->resume();
                // The whole frame, not only what changed: the modeset above
                // put up our spare buffer, and a still screen (the greeter)
                // has no damage, so it stayed black until the mouse moved.
                // Waking from suspend comes this way too (the kernel switches VTs
                // around it), and the suspend may have lost our timers: the frame
                // timer among them, so nothing was drawn until input came.
                if (const int n = lp->rearmTimers(); n > 0)
                    LOG_INFO("[seat] {} timers started again", n);
                g_scene_dirty = g_show_whole = true;
                LOG_INFO("[seat] back on our VT — display set up again, repainting");
            });
    }

    std::cout << "FreeBSD-X Master is up and running.\n" << std::flush;
    startReached("running");
    {
        const std::size_t outs = drm_ptr ? drm_ptr->outputs().size() : comp->outputCount();
        fbx::event::info("Desktop started (" + peer::ownDirectory() + "; "
                         + (comp->isSoftware() ? "software rendering, " + comp->deviceName() : "GPU: " + comp->deviceName())
                         + "; " + std::to_string(outs) + (outs == 1 ? " screen" : " screens")
                         + (g_headless ? "; headless" : "") + ")");
    }
    window_stack.setOnPlace([](const std::string& app, const place::Place& p) {
        (void)AppSettingsService::store().set(app, AppSettingsService::kWindow, place::format(p));
    });
    AppSettingsService::setOnReset([] { window_stack.forgetApps(); });
    WarmPages::start();
    loop->run();
    window_stack.tellPlaces();   // (those open now were never closed)
    FilesService::stopAll();     // no copy is left half done
    FetchBroker::sessionEnds();  // (before what's to be saved is waited for: ended as asked, the tabs aren't asked about)
    const bool notes = DataHelper::flush(3000);
    if (!safestore::flush(3000) || !notes) LOG_ERROR("Some changes to notes, events or contacts aren't saved");
    if (socketclaim::stillMine(kSocketPath, g_socket_mine)) unlink(kSocketPath);   // (not another's made since)

    // Bring the console keyboard back FIRST (before the GPU/seat teardown) so the
    // text console is usable the instant we hand it back — even if later steps are
    // slow. No-op if we never grabbed (headless / no controlling tty).
    restoreConsoleKeyboard();

    // ── Emergency-safe teardown ───────────────────────────────────────────────
    // Recover the seat FIRST and above everything else — restore the console
    // CRTC and drop DRM master — then hard-exit. We deliberately do NOT run the
    // full destructor chain: those destructors do blocking GPU (vkDeviceWaitIdle)
    // and seat (closeDevice round trip) work, plus we'd wait on child processes,
    // any of which can wedge in the kernel and hang shutdown forever, freezing
    // the seat before the CRTC is handed back. The kernel reclaims our fds, GPU
    // allocations and DRM master on _exit; xsessiond sees the disconnect. The only
    // thing the kernel will NOT do for us is re-point the CRTC at the console
    // framebuffer (checked live on the native seat too: after a clean exit the
    // last desktop frame stayed up until a VT switch), so that one step we
    // must do ourselves, up front.

    // Make any remaining closeDevice() calls local (no blocking daemon trips).
    if (seat) seat->beginShutdown();
    pads.reset();                 // (it closes its files through the seat)

    // Left dark by idle: the displays and backlight back on for the console.
    if (g_dpms_off && drm_ptr) {
        (void)drm_ptr->setDpms(true);
        g_dpms_off = false;
    }
    if (!HeadlessService::isHeadless()) BacklightService::leaveIdleNow();

    // Drain a possibly-pending page flip so the restore modeset isn't -EBUSY.
    if (g_flips.any()) drainDrmEvents(drm_ptr, 100);

    // Signed in or out, with xsessiond starting the next one: it keeps the VT and
    // our last frame until that has drawn its own. (Not when stopped by a signal,
    // or starting again in the same session: the console then, as ever.)
    const bool held = g_native_vt && drm_ptr && g_exit_code == 0 && g_stop_signal == 0
                      && (sign_in_only || g_own_session) && g_native_vt->holdScreen(drm_ptr->consoleScreens());
    if (held) {
        std::cout << "[teardown] the screen stays as it is for the next one\n" << std::flush;
        drm_ptr->leaveOnScreen();
    }

    // Put the console's framebuffer back on screen ourselves, before our
    // framebuffers are freed (freeing the one on screen would blank it first).
    // The kernel doesn't do this when we close the device.
    if (drm_ptr && !held) {
        drm_ptr->restoreSavedCrtcs();
        releaseFbCache(drm_ptr);
    }

    // Restore the saved console CRTC and drop DRM master. ~DrmDevice's per-device
    // closeDevice is now a no-op (beginShutdown), so this does not block.
    if (!held) std::cout << "[teardown] restoring console (CRTC + drop master)...\n" << std::flush;
    drm.reset();

    // Close the seat: dropping the xsessiond connection ends our device leases
    // and xsessiond puts the VT back to text mode with a normal keyboard (it does
    // the same if we crash). Without the native seat, restoreConsoleKeyboard()
    // above already gave the keyboard back.
    std::cout << "[teardown] closing seat (xsessiond restores the VT)...\n" << std::flush;
    seat.reset();

    // Nudge the desktop session to exit (fire-and-forget), then hard-exit so the
    // GPU (vkDeviceWaitIdle) and libinput destructors can't wedge the seat we
    // just handed back.
    std::cout << "[teardown] signalling desktop session...\n" << std::flush;
    shutdown_children();

    if (udev_ctx) udev_unref(udev_ctx);
    std::cout << "[teardown] complete — exiting.\n" << std::flush;
    if (g_exit_code == shared::kSessionRestartExitCode) fbx::event::info("Desktop stopped, to start again");
    else if (g_exit_code == kSoftwareExitCode) fbx::event::warn("Desktop stopped, to start again in software (the GPU stopped)");
    else if (g_stop_signal != 0) fbx::event::info(std::string("Desktop stopped (") + strsignal(g_stop_signal) + ")");
    else fbx::event::info("Desktop stopped");
    _exit(g_exit_code);
}
