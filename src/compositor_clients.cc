// The compositor: clients connecting on the XBus socket. Moved out of main() (review #8);
// compositor_loop.h says how the parts fit together.

#include "xserver/security_context_service.h"
#include "xserver/compositor_loop.h"
#include "xserver/compositor_state.h"
#include <sys/types.h>
#include <sys/time.h>
#include <sys/resource.h>

#include <cstdio>
#include "xserver/fs_noexcept.h"
#include "xserver/key_repeat.h"
#include "xserver/fetch_broker.h"
#include "xserver/buffer_releases.h"
#include "xserver/crash_handler.h"
#include "xserver/crash_reporter_service.h"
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
#include "xserver/app_settings.h"
#include "xserver/files_service.h"
#include "xserver/media_player_service.h"
#include "xserver/consent_broker.h"
#include "xserver/file_chooser_service.h"
#include "xserver/print_service.h"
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

// The shell has a new surface: until its first frame it can't show what's asked of it.
static bool g_shell_is_new = false;

void acceptClient(CompositorContext& c) {
    [[maybe_unused]] auto& comp = c.comp;
    [[maybe_unused]] auto& drm_ptr = c.drm_ptr;
    [[maybe_unused]] auto& loop = c.loop;
    [[maybe_unused]] auto& input = c.input;
    [[maybe_unused]] const uint32_t screen_w = c.screen_w;
    [[maybe_unused]] const uint32_t screen_h = c.screen_h;
    [[maybe_unused]] const int m_fd = c.master_fd;
    struct sockaddr_un c_addr; socklen_t c_len = sizeof(c_addr);
    // SOCK_NONBLOCK is essential: the compositor is single-threaded, so a
    // blocking sendmsg to a client whose receive buffer has filled (e.g. a
    // busy-rendering xshell that isn't draining broadcasts fast enough) would
    // stall the whole event loop — freezing input, XBus and presentation.
    // Non-blocking sends return EAGAIN instead and simply drop that message.
    int c_fd = accept4(m_fd, (struct sockaddr*)&c_addr, &c_len, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (c_fd >= 0 && !peer::isOurUserOrRoot(c_fd)) {
        std::cerr << "[xserver] IPC connection from another user of this computer: refused\n";
        ::close(c_fd);
        return;
    }
    if (c_fd >= 0) {
        std::cout << "[xserver] IPC Connection ACCEPTED (FD: " << c_fd << ")\n" << std::flush;
        auto c_sock = std::make_shared<IpcSocket>(UniqueFd(c_fd));
        RegisterClientForBroadcast(c_sock);
        (void)loop->addFd(c_fd, [c_sock, c_fd, comp, screen_w, screen_h, drm_ptr]() {
            (void)c_sock->flushUnsent();   // (it reads: maybe there's room for the rest of one now)
            // Zero-alloc receive: data lands in a pool slot, no heap allocation.
            UniqueFd f;
            auto slot_res = c_sock->receiveIntoSlot(XBusMessagePool::global(), f);
            if (!slot_res) {
                if (slot_res.error().value() != EAGAIN && slot_res.error().value() != EWOULDBLOCK) {
                    std::cout << "[xserver] Client disconnected or error on FD " << c_fd << ": " << slot_res.error().message() << "\n" << std::flush;
                }
                g_loop->removeFd(c_fd);
                // Do NOT close(c_fd) here: c_sock's IpcSocket owns this fd via
                // UniqueFd and closes it exactly once when the socket is released.
                // A raw close() frees the fd number while UniqueFd still owns it;
                // the next accept4() (e.g. the shell reconnecting right after the
                // greeter exits) reuses that number, then the lingering UniqueFd
                // destructor closes it again — killing the new client's socket.
                // That double-close was the intermittent greeter->shell handoff
                // failure (EBADF / ECONNABORTED on the freshly-connected shell).

                tabGone(c_sock);   // (a Browser's tab: the next has its place)

                std::vector<uint32_t> to_remove;
                for (const auto& [id, client] : g_surface_clients) {
                    if (client == c_sock) to_remove.push_back(id);
                }
                for (uint32_t id : to_remove) {
                    window_stack.removeWindow(id);
                    releaseSurfaceImages(comp.get(), id);
                    g_releases.forget(id);
                    g_close_requests.forget(id);
                    g_surface_clients.erase(id);
                    g_subsurface_ids.erase(id);
                    g_layer_surface_ids.erase(id);
                }
                for (const uint32_t id : to_remove) windowLeft(id);
                AccessibilityService::OnClientDisconnected(c_sock);
                SecurityContextService::OnClientDisconnected(c_sock);
                if (const auto crash = CrashReporterService::news()) {   // (written before it went)
                    XBusMessage b{};
                    std::strncpy(b.service_name_, "com.freebsdx.CrashReporter", sizeof(b.service_name_) - 1);
                    b.opcode_ = static_cast<uint32_t>(shared::CrashOpcode::ReportAdded);
                    std::memcpy(b.payload_, &*crash, sizeof(*crash));
                    BroadcastXBusMessage(b);
                }
                if (std::ranges::find(to_remove, 999u) != to_remove.end()) {
                    // The shell: its popups are gone, and the keys go back to the window.
                    shellregion::set({});
                    shellKeyboardGrab(false);
                }
                if (!to_remove.empty()) g_scene_dirty = true;
                // An app that ended without closing its window (a crash) left its taskbar button.
                if (!to_remove.empty()) RebuildAndBroadcastWindowList(&window_stack);
                // Detach this client from any terminal sessions it held.
                TerminalService::OnClientDisconnect(c_sock);
                TrayService::ownerGone(c_sock);
                IdleService::onClientDisconnect(c_sock);
                FilesService::onClientDisconnect(c_sock);
                AudioService::getInstance().onClientDisconnect(c_sock);
                MediaPlayerService::onClientDisconnect(c_sock);
                return;
            }
            // `slot` is RAII — released back to the pool at end of scope.
            auto& slot = *slot_res;
            auto d = slot->span(); // std::span<const uint8_t>, no copy
            
            bool has_focus = false;
            if (g_surface_clients.contains(focused_surface)) {
                has_focus = (g_surface_clients[focused_surface] == c_sock);
            }

            // Everything here runs on the compositor thread: a slow handler
            // freezes input and drawing. Name any that takes over 50 ms, and say so
            // when it isn't the handler's doing: it never waited, and did little, but
            // others had the processor (a build, many tests at once).
            const auto t_handler = std::chrono::steady_clock::now();
            rusage before{};
            ::getrusage(RUSAGE_THREAD, &before);
            XBusResult x_res = XBusDispatcher::ProcessMessage(c_sock, d, f, comp.get(), &window_stack, has_focus, drm_ptr);
            if (auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t_handler).count();
                ms > 50 && d.size() >= sizeof(shared::XBusMessage)) {
                const auto* m = reinterpret_cast<const shared::XBusMessage*>(d.data());
                if (m->magic_ == shared::XBUS_MAGIC) {
                    rusage after{};
                    ::getrusage(RUSAGE_THREAD, &after);
                    const auto worked = [](const rusage& u) {
                        return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000 +
                               (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000;
                    };
                    const long own = worked(after) - worked(before);
                    const bool only_busy = after.ru_nvcsw == before.ru_nvcsw && own <= 50;
                    std::cerr << "[xserver] slow XBus handler: " << std::string(m->service_name_, strnlen(m->service_name_, sizeof(m->service_name_)))
                              << " op " << m->opcode_ << " took " << ms << " ms ";
                    if (only_busy) std::cerr << "(the processor was busy: " << own << " ms its own)\n";
                    // (Short of memory, what it touches is read back from disk: not its fault.)
                    else if (const long pages = after.ru_majflt - before.ru_majflt; pages > 0)
                        std::cerr << "(blocks the desktop; " << pages << " pages read from disk)\n";
                    else           std::cerr << "(blocks the desktop)\n";
                }
            }
            if (x_res.consumed) return;
            
            // Wayland bridge title update (64 bytes, distinct from RenderMessage 36)
            // A client may only touch surfaces it registered. Surface ids
            // are chosen by clients, so without this an app could close,
            // draw into or retitle another app's window — or take over the
            // shell's id 999.
            auto owned_by_other = [&](uint32_t id) {
                auto it = g_surface_clients.find(id);
                return it != g_surface_clients.end() && it->second != c_sock;
            };
            if (d.size() == sizeof(BridgeTitleMessage)) {
                const auto* t = reinterpret_cast<const BridgeTitleMessage*>(d.data());
                if (owned_by_other(t->surface_id_)) return;
                window_stack.setWindowTitle(t->surface_id_, t->title_);
                noteTitled(t->surface_id_);
                g_scene_dirty = true;   // its title bar shows it
                RebuildAndBroadcastWindowList(&window_stack);
                return;
            }

            if (d.size() >= sizeof(RenderMessage)) {
                const auto* r = reinterpret_cast<const RenderMessage*>(d.data());
                if (owned_by_other(r->surface_id_)) {
                    std::cerr << "[xserver] DENIED: surface " << r->surface_id_
                              << " belongs to another client\n";
                    if (r->status_ == RenderMessageStatus::SurfaceCreated ||
                        r->status_ == RenderMessageStatus::ShellSurfaceCreated) {
                        RenderMessage rej{};   // zero size: the client unblocks and gives up
                        rej.surface_id_ = r->surface_id_; rej.status_ = RenderMessageStatus::SurfaceReady;
                        (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&rej), sizeof(rej)});
                    }
                    return;
                }
                // 998/999 are the lock screen's and the shell's (and two more the desktop's): only an
                // approved shell surface may take them.
                const bool shell_id = r->surface_id_ == 998u || r->surface_id_ == 999u ||
                                      r->surface_id_ == shared::kDesktopSurfaceId || r->surface_id_ == shared::kSecondBarSurfaceId;
                const bool creating = r->status_ == RenderMessageStatus::SurfaceCreated ||
                                      r->status_ == RenderMessageStatus::SubsurfaceCreated ||
                                      r->status_ == RenderMessageStatus::LayerSurfaceCreated;
                if (shell_id && creating) {
                    std::cerr << "[xserver] DENIED: surface id " << r->surface_id_ << " is reserved for the shell\n";
                    if (r->status_ == RenderMessageStatus::SurfaceCreated) {
                        RenderMessage rej{};
                        rej.surface_id_ = r->surface_id_; rej.status_ = RenderMessageStatus::SurfaceReady;
                        (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&rej), sizeof(rej)});
                    }
                    return;
                }
                if (r->status_ == RenderMessageStatus::SubsurfaceCreated && owned_by_other(r->stride_)) {
                    std::cerr << "[xserver] DENIED: subsurface " << r->surface_id_
                              << " on another client's window " << r->stride_ << "\n";
                    return;
                }
                if (r->status_ == RenderMessageStatus::SubsurfaceCreated) {
                    // stride_ = parent_id, damage_x_ = sub_x, damage_y_ = sub_y
                    if (g_surface_clients.size() >= kMaxSurfaces) {
                        std::cerr << "[xserver] Surface cap (" << kMaxSurfaces << ") reached; ignoring subsurface ID " << r->surface_id_ << "\n";
                        return;
                    }
                    uint32_t parent_id = r->stride_;
                    window_stack.addSubsurface(r->surface_id_, parent_id,
                                               r->damage_x_, r->damage_y_);
                    g_surface_clients[r->surface_id_] = c_sock;
                    g_subsurface_ids.insert(r->surface_id_);
                    std::cout << "[xserver] Subsurface CREATED (ID: " << r->surface_id_
                              << " parent=" << parent_id << ")\n";
                    // No SurfaceReady reply needed — subsurfaces have no xdg_toplevel
                } else if (r->status_ == RenderMessageStatus::LayerSurfaceCreated) {
                    // stride_ = layer (0-3), damage_x_/y_ = resolved position, width_/height_ = size
                    if (g_surface_clients.size() >= kMaxSurfaces) {
                        std::cerr << "[xserver] Surface cap (" << kMaxSurfaces << ") reached; ignoring layer surface ID " << r->surface_id_ << "\n";
                        return;
                    }
                    g_surface_clients[r->surface_id_] = c_sock;
                    g_layer_surface_ids.insert(r->surface_id_);
                    window_stack.addLayerSurface(r->surface_id_, r->stride_,
                                                  r->damage_x_, r->damage_y_,
                                                  static_cast<float>(r->width_),
                                                  static_cast<float>(r->height_));
                    std::cout << "[xserver] Layer Surface CREATED (ID: " << r->surface_id_
                              << " layer=" << r->stride_ << ")\n";
                    // No SurfaceReady reply; bridge manages configure flow directly.
                } else if (r->status_ == RenderMessageStatus::DialogModalSet) {
                    window_stack.setModal(r->surface_id_, true);
                    std::cout << "[xserver] Dialog modal SET (ID: " << r->surface_id_ << ")\n";
                } else if (r->status_ == RenderMessageStatus::DialogModalUnset) {
                    window_stack.setModal(r->surface_id_, false);
                    std::cout << "[xserver] Dialog modal UNSET (ID: " << r->surface_id_ << ")\n";
                } else if (r->status_ == RenderMessageStatus::ToplevelParentSet) {
                    uint32_t parent_id = r->stride_;
                    window_stack.setToplevelParent(r->surface_id_, parent_id);
                    std::cout << "[xserver] Toplevel parent set: " << r->surface_id_
                              << " → parent " << parent_id << "\n";
                } else if (r->status_ == RenderMessageStatus::WindowAsked) {
                    if (g_surface_clients.contains(r->surface_id_)) windowAsked(r->surface_id_, static_cast<shared::WindowAsk>(r->stride_));
                } else if (r->status_ == RenderMessageStatus::ResizeBegin) {
                    uint32_t edges = r->stride_;
                    windowAskedToResize(r->surface_id_, edges);
                } else if (r->status_ == RenderMessageStatus::SurfaceCreated || r->status_ == RenderMessageStatus::ShellSurfaceCreated) {
                    // Surface id 0 is never legitimate: the shell is 999 and apps
                    // use a nonzero (pid-derived) id. A zero id here means a stray
                    // or misframed message got parsed as a RenderMessage (the XBus
                    // stream is unframed). Honouring it would add an empty
                    // (VK_NULL_HANDLE) window over the desktop — hiding the icons —
                    // and steal input focus (focused_surface = 0), so drop it.
                    if (r->surface_id_ == 0) {
                        // Defensive: surface id 0 is never valid. With the
                        // SOCK_SEQPACKET transport this should no longer occur,
                        // but keep the guard so a stray/malformed message can't
                        // create a phantom window that hides the desktop.
                        std::cerr << "[xserver] Ignoring SurfaceCreated with invalid id 0\n";
                        return;
                    }
                    if (g_surface_clients.size() >= kMaxSurfaces) {
                        std::cerr << "[xserver] Surface cap (" << kMaxSurfaces << ") reached; rejecting surface ID " << r->surface_id_ << "\n";
                        // Send SurfaceReady with zero dims so the client unblocks and can exit cleanly.
                        RenderMessage rej{};
                        rej.surface_id_ = r->surface_id_; rej.status_ = RenderMessageStatus::SurfaceReady;
                        rej.width_ = 0; rej.height_ = 0; rej.stride_ = 0;
                        (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&rej), sizeof(rej)});
                        return;
                    }
                    bool is_s = (r->status_ == RenderMessageStatus::ShellSurfaceCreated);
                    if (is_s && !mayRegisterShellSurface(c_sock->fd(), r->surface_id_)) {
                        std::cerr << "[xserver] DENIED: shell surface " << r->surface_id_
                                  << " from a process that isn't a shell binary\n";
                        RenderMessage rej{};   // zero size: the client unblocks and gives up
                        rej.surface_id_ = r->surface_id_; rej.status_ = RenderMessageStatus::SurfaceReady;
                        (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&rej), sizeof(rej)});
                        return;
                    }
                    // Logical screen dims (apps lay out in logical pixels; the
                    // compositor scales to physical).
                    float sc0 = window_stack.getOutputScale(0);
                    uint32_t full_w = static_cast<uint32_t>(screen_w / sc0);
                    uint32_t full_h = static_cast<uint32_t>(screen_h / sc0);
                    uint32_t win_w, win_h;
                    // Which step held the desktop up, if a window's opening did (1.5 s once,
                    // 2026-12-30, the Video Player's, 13 ms of it working): said, not guessed.
                    const auto opened = std::chrono::steady_clock::now();
                    auto step_at = opened;
                    const char* slowest = nullptr;
                    long slowest_ms = 0;
                    const auto step = [&](const char* what) {
                        const auto t = std::chrono::steady_clock::now();
                        if (const long ms = std::chrono::duration_cast<std::chrono::milliseconds>(t - step_at).count(); ms > slowest_ms) { slowest_ms = ms; slowest = what; }
                        step_at = t;
                    };
                    struct Said {
                        const std::chrono::steady_clock::time_point& from; const char*& what; long& ms; uint32_t id;
                        ~Said() {
                            const long all = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
                            if (all > 100) std::cerr << "[xserver] window " << id << " took " << all << " ms to open, " << ms << " of it " << (what ? what : "?") << "\n";
                        }
                    } said{opened, slowest, slowest_ms, r->surface_id_};
                    if (is_s) {
                        std::cout << "[xserver] Shell Surface CREATED (ID: " << r->surface_id_ << ")\n";
                        if (r->surface_id_ == 999u) g_shell_is_new = true;
                        if (r->surface_id_ != shared::kDesktopSurfaceId) c_sock->setTrusted(true);   // (the desktop's icons aren't)
                        win_w = full_w; win_h = full_h;
                        // The second screen's taskbar: that screen's width, the taskbar's height
                        // (with no second screen, as if there were one like the first).
                        if (r->surface_id_ == shared::kSecondBarSurfaceId) {
                            const auto bar = window_stack.secondBar();
                            win_w = bar ? static_cast<uint32_t>(bar->w) : full_w;
                            win_h = static_cast<uint32_t>(kDockHeight);
                        }
                        // (Logical, as every window's size is: the physical one was 2× too big
                        // at 200%.)
                        window_stack.addShellWindow(r->surface_id_, VK_NULL_HANDLE, static_cast<float>(win_w), static_cast<float>(win_h));
                    } else {
                        std::cout << "[xserver] App Surface CREATED (ID: " << r->surface_id_ << ")\n";
                        // Apps open as a centered window, not fullscreen, so the
                        // desktop/panels stay visible around them and the window's
                        // close button isn't pinned to the top-left launcher area.
                        win_w = std::min<uint32_t>(1200u, static_cast<uint32_t>(full_w * 0.72f));
                        win_h = std::min<uint32_t>(820u,  static_cast<uint32_t>(full_h * 0.80f));
                        window_stack.addWindow(r->surface_id_, VK_NULL_HANDLE,
                                               static_cast<float>(win_w), static_cast<float>(win_h));
                        step("adding it");
                        if (peer::startedWith(c_sock->fd(), "xweb-handoff:") && !takeHandoffBeforeWindow(c_sock.get()))
                            holdForHandoff(r->surface_id_);
                        step("asking how it was started");
                        const bool resizes = r->stride_ == shared::kResizes;
                        if (resizes) window_stack.setResizes(r->surface_id_);
                        if (r->stride_ == shared::kAsksSizes) window_stack.setAsks(r->surface_id_);
                        // Where the app's last window was, and that size.
                        const std::string app = AppSettingsService::appOf(c_sock);
                        step("finding which app it is");
                        std::optional<place::Place> last;
                        if (!app.empty())
                            if (const auto kept = AppSettingsService::store().get(app, AppSettingsService::kWindow)) last = place::parse(*kept);
                        step("reading where it was last");
                        const auto size = window_stack.placeWindow(r->surface_id_, app, last, resizes);
                        step("placing it");
                        win_w = static_cast<uint32_t>(size.width_);
                        win_h = static_cast<uint32_t>(size.height_);
                    }
                    const bool scales = static_cast<uint32_t>(r->geom_x_) == shared::kScales;
                    if (scales) window_stack.setScales(r->surface_id_);
                    // It draws its own title bar: one window, as tall as both together.
                    const bool own_bar = !is_s && static_cast<uint32_t>(r->geom_w_) == shared::kDrawsBar &&
                                         r->stride_ == shared::kResizes;
                    if (own_bar) {
                        window_stack.setOwnBar(r->surface_id_, static_cast<float>(std::clamp(r->geom_h_, shared::kBarMin, shared::kBarMax)));
                        win_h += static_cast<uint32_t>(kTitleBarHeight);
                        window_stack.setResizes(r->surface_id_);   // (its size changed: told again)
                    }
                    g_surface_clients[r->surface_id_] = c_sock;
                    g_releases.forget(r->surface_id_);   // (an id used before)
                    g_close_requests.forget(r->surface_id_);
                    if (!is_s && static_cast<uint32_t>(r->geom_y_) == shared::kAsksToClose)
                        g_close_requests.asks(r->surface_id_);
                    if (r->buffer_index_ == shared::kReleases) g_releases.want(r->surface_id_);
                    if (!is_s) {
                        focused_surface = r->surface_id_;
                        RebuildAndBroadcastWindowList(&window_stack);
                        step("telling the others of it");
                    }
                    RenderMessage a{};
                    a.surface_id_ = r->surface_id_; a.status_ = RenderMessageStatus::SurfaceReady; a.width_ = win_w; a.height_ = win_h; a.stride_ = comp->getStride(); a.buffer_index_ = shared::kResizes;
                    if (scales) { a.geom_x_ = static_cast<int32_t>(shared::kScales); a.damage_x_ = sc0; }   // "draw at this scale"
                    if (own_bar) { a.geom_w_ = static_cast<int32_t>(shared::kDrawsBar); a.geom_h_ = static_cast<int32_t>(kButtonsWidth); }
                    (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&a), sizeof(a)});
                    step("answering it");
                    if (r->buffer_index_ == shared::kReleases) {   // "I send releases" (protocol.h)
                        RenderMessage hello{};
                        hello.surface_id_ = r->surface_id_;
                        hello.status_ = RenderMessageStatus::BufferReleased;
                        hello.buffer_index_ = shared::kReleases;
                        (void)c_sock->sendSurely({reinterpret_cast<const uint8_t*>(&hello), sizeof(hello)});
                    }
                } else if (r->status_ == RenderMessageStatus::FrameReady) {
                    // A surface's first frame, then (FBX_LOG_FRAMES=1) every 60th: frame by
                    // frame, these were most of the log.
                    static const bool every = [] { const char* e = std::getenv("FBX_LOG_FRAMES"); return e && *e == '1'; }();
                    static std::unordered_set<uint32_t> drawn;
                    static int frame_ready_count = 0;
                    const bool first = drawn.insert(r->surface_id_).second;
                    if (first || (every && frame_ready_count % 60 == 0))
                        std::cout << "[xserver] FrameReady received from ID: " << r->surface_id_ << " (Valid FD: " << (f.isValid() ? "YES" : "NO") << ")"
                                  << (first ? " (its first)" : "") << "\n";
                    ++frame_ready_count;
                    // The shell, started again after a crash: what was asked of the one before.
                    if (r->surface_id_ == 999u && std::exchange(g_shell_is_new, false)) {
                        consent::askAgain();
                        FileChooserService::askAgain();
                        PrintService::askAgain();
                    }
                    if (!g_surface_clients.contains(r->surface_id_)) {
                        std::cerr << "[xserver] FrameReady for unknown surface " << r->surface_id_ << "; discarding\n";
                        return;
                    }
                    if (f.isValid()) {
                        // For subsurfaces, damage_x_/y_ carry the updated sub-position
                        if (g_subsurface_ids.contains(r->surface_id_))
                            window_stack.updateSubsurfacePosition(r->surface_id_,
                                                                  r->damage_x_, r->damage_y_);
                        // Double-buffering: the client alternates between two
                        // render buffers and names the one it just finished in
                        // buffer_index_. Import each buffer once (they alias
                        // distinct client memory), then composite the named one.
                        // The client is drawing into the OTHER buffer now, so
                        // the scanout never samples a buffer mid-rewrite.
                        uint32_t bi = r->buffer_index_ & 1;
                        const uint32_t generation = r->buffer_index_ >> 1;
                        const bool sane = r->width_ > 0 && r->height_ > 0 && r->width_ <= 16384 && r->height_ <= 16384;
                        auto& held = g_surface_buffers[r->surface_id_]; // value-inits to {NULL,NULL}
                        auto& bufs = held.images;
                        // A resized window's new buffers: imported again, and the old
                        // ones let go (nothing's being drawn from them: composite()
                        // waits for the GPU). One that can't be leaves the old shown.
                        const bool renewed = generation != held.generation;
                        if (sane && (renewed || bufs[bi] == VK_NULL_HANDLE)) {
                            auto i = comp->importExternalBuffer(f.release(), r->width_, r->height_);
                            if (i) {
                                if (renewed) {
                                    for (VkImage& old : bufs)
                                        if (old != VK_NULL_HANDLE) comp->releaseImage(std::exchange(old, VK_NULL_HANDLE));
                                    g_releases.drop(r->surface_id_);   // the old pair's are moot
                                    held.shown = -1;
                                }
                                held.generation = generation;
                                bufs[bi] = i.value();
                            } else if (renewed) {
                                std::cerr << "[xserver] Can't import surface " << r->surface_id_ << "'s resized buffer\n";
                                return;
                            }
                        }
                        if (bufs[bi] != VK_NULL_HANDLE) {
                            // The buffer shown before is read by nothing drawn from now
                            // on; a frame the GPU is still drawing may read it, though.
                            // (One that couldn't be replaced stays shown: no release.)
                            if (held.shown >= 0 && held.shown != static_cast<int>(bi)) {
                                g_releases.switchedOff(r->surface_id_, (held.generation << 1) | static_cast<uint32_t>(held.shown), comp->frameBusy());
                                sendReleases();
                            }
                            held.shown = static_cast<int>(bi);
                            g_surface_images[r->surface_id_] = bufs[bi]; // active alias (non-owning)
                            // Its pixels to a logical one, if it says (kScales): 1 if not.
                            const float frame_scale = r->stride_ >= 500 && r->stride_ <= 4000 && window_stack.scales(r->surface_id_)
                                                          ? static_cast<float>(r->stride_) / 1000.0f : 1.0f;
                            const auto shown = shmframe::shownAt(r->stride_, shared::kSized, r->damage_width_, r->damage_height_);
                            window_stack.updateSurface(r->surface_id_, bufs[bi], r->width_, r->height_, r->damage_x_, r->damage_y_,
                                                       r->damage_width_, r->damage_height_, frame_scale, {shown.width, shown.height});
                            if (!g_subsurface_ids.contains(r->surface_id_))
                                noteDrawn(r->surface_id_, static_cast<float>(r->width_) / frame_scale, static_cast<float>(r->height_) / frame_scale);
                        }
                        // Apply committed window geometry (shadows/CSD border offset).
                        if (r->geom_w_ > 0)
                            window_stack.setWindowGeometry(r->surface_id_,
                                r->geom_x_, r->geom_y_, r->geom_w_, r->geom_h_);
                    }
                    g_scene_dirty = true;  // a client presented a new frame
                } else if (r->status_ == RenderMessageStatus::ShmFrame) {
                    if (!g_surface_clients.contains(r->surface_id_)) return;
                    const size_t bytes = shmframe::frameBytes(r->width_, r->height_);
                    if (!f.isValid() || !shmframe::safeToMap(f.get(), bytes)) {
                        std::cerr << "[xserver] Refusing a shared-memory frame for surface " << r->surface_id_ << "\n";
                        return;
                    }
                    void* pixels = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, f.get(), 0);
                    if (pixels == MAP_FAILED) return;
                    releaseSurfaceImages(comp.get(), r->surface_id_);
                    auto i = comp->createImageFromPixels(static_cast<const uint8_t*>(pixels), r->width_, r->height_);
                    ::munmap(pixels, bytes);
                    if (i) {
                        g_surface_images[r->surface_id_] = i.value();     // owned, like a solid colour
                        const auto shown = shmframe::shownAt(r->stride_, shared::kSized, r->damage_width_, r->damage_height_);
                        window_stack.updateSurface(r->surface_id_, i.value(), r->width_, r->height_,
                            r->damage_x_, r->damage_y_, r->damage_width_, r->damage_height_, 1.0f, {shown.width, shown.height});
                        if (!g_subsurface_ids.contains(r->surface_id_))
                            noteDrawn(r->surface_id_, static_cast<float>(r->width_), static_cast<float>(r->height_));
                        if (g_subsurface_ids.contains(r->surface_id_))
                            window_stack.updateSubsurfacePosition(r->surface_id_, r->damage_x_, r->damage_y_);
                        if (r->geom_w_ > 0)
                            window_stack.setWindowGeometry(r->surface_id_, r->geom_x_, r->geom_y_, r->geom_w_, r->geom_h_);
                    }
                    g_scene_dirty = true;
                } else if (r->status_ == RenderMessageStatus::SolidColor) {
                    // stride_ = ARGB color (0xAARRGGBB); no fd — always recreate image
                    if (!g_surface_clients.contains(r->surface_id_)) {
                        std::cerr << "[xserver] SolidColor for unknown surface " << r->surface_id_ << "; discarding\n";
                        return;
                    }
                    releaseSurfaceImages(comp.get(), r->surface_id_);
                    auto i = comp->createSolidColorImage(r->stride_);
                    if (i) {
                        g_surface_images[r->surface_id_] = i.value();
                        window_stack.updateSurface(r->surface_id_, i.value(),
                            r->width_, r->height_,
                            r->damage_x_, r->damage_y_,
                            r->damage_width_, r->damage_height_);
                    }
                    g_scene_dirty = true;  // solid-color surface updated
                } else if (r->status_ == RenderMessageStatus::ChangedArea) {
                    if (g_surface_clients.contains(r->surface_id_))
                        window_stack.addChanged(r->surface_id_, {r->damage_x_, r->damage_y_, r->damage_width_, r->damage_height_});
                } else if (r->status_ == RenderMessageStatus::BarSpans) {
                    if (!g_surface_clients.contains(r->surface_id_)) return;
                    const Window::BarSpan all[4] = {
                        {r->damage_x_, r->damage_y_}, {r->damage_width_, r->damage_height_},
                        {static_cast<float>(r->geom_x_), static_cast<float>(r->geom_y_)},
                        {static_cast<float>(r->geom_w_), static_cast<float>(r->geom_h_)}};
                    window_stack.addBarSpans(r->surface_id_, {all, all + std::min<uint32_t>(r->width_, 4)},
                                             r->stride_ == 0, r->buffer_index_ == 1, r->height_ == 1, shared::kMaxBarSpans);
                    g_scene_dirty = true;   // (its buttons' signs may be another colour)
                } else if (r->status_ == RenderMessageStatus::BarTab) {
                    if (!g_surface_clients.contains(r->surface_id_)) return;
                    window_stack.addBarTab(r->surface_id_,
                                           {r->width_, {r->damage_x_, r->damage_y_}, {r->damage_width_, r->damage_height_}},
                                           r->stride_ == 0, r->buffer_index_ == 1, shared::kMaxBarTabs);
                } else if (r->status_ == RenderMessageStatus::CloseRequested) {
                    const auto it = g_surface_clients.find(r->surface_id_);
                    if (it != g_surface_clients.end() && it->second == c_sock && peer::isOneOf(c_sock->fd(), {"browser", "xwebview"}))
                        tabAnswered(r->surface_id_, static_cast<shared::TabClosing>(r->stride_), r->width_ == 1);
                    else
                        g_close_requests.answered(r->surface_id_);   // "got it": it isn't hanging
                } else if (r->status_ == RenderMessageStatus::SurfaceClosed) {
                    g_scene_dirty = true;  // a window went away
                    // With it, what hangs on it (its menus, its dialogs) that's the same
                    // app's: an app that goes on running left them on the screen.
                    std::vector<uint32_t> gone{r->surface_id_};
                    const auto owner_it = g_surface_clients.find(r->surface_id_);
                    const auto owner = owner_it != g_surface_clients.end() ? owner_it->second : c_sock;
                    for (uint32_t id : window_stack.attachedTo(r->surface_id_))
                        if (const auto it = g_surface_clients.find(id); it != g_surface_clients.end() && it->second == owner)
                            gone.push_back(id);
                    // Keys that were going to a menu go back to its window.
                    uint32_t parent = 0;
                    for (const auto& w : window_stack.getWindows())
                        if (w.surface_id_ == r->surface_id_ && w.is_subsurface_) parent = w.parent_id_;
                    for (auto it = gone.rbegin(); it != gone.rend(); ++it) {   // (the farthest first)
                        const uint32_t id = *it;
                        g_close_requests.forget(id);
                        window_stack.removeWindow(id);
                        releaseSurfaceImages(comp.get(), id);
                        g_releases.forget(id);
                        g_surface_clients.erase(id);
                        g_subsurface_ids.erase(id);
                        g_layer_surface_ids.erase(id);
                    }
                    if (std::ranges::find(gone, focused_surface) != gone.end() && g_surface_clients.contains(parent)) focused_surface = parent;
                    for (const uint32_t id : gone) {
                        windowLeft(id);
                        AccessibilityService::surfaceGone(id);
                        SecurityContextService::OnSurfaceClosed(id);
                    }
                    RebuildAndBroadcastWindowList(&window_stack);
                }
            }
        });
    }
}

}  // namespace fbx::xserver::compositor
