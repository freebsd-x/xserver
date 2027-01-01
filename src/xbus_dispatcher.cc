#include "xserver/replace_file.h"
#include "xserver/aside.h"
#include "shared/personal_data.h"
#include "xkit/translator.h"
#include "xserver/mic_input.h"
#include "shared/app_data.h"
#include "xserver/shell_input_region.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/cursor_glyphs.h"
#include <sys/stat.h>
#include "xserver/peer_identity.h"
#include "xserver/compositor_state.h"
#include "xserver/wire_string.h"
#include "xserver/xbus_policy.h"
#include "xserver/consent_broker.h"
#include "xserver/desktop_services.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/display_service.h"
#include "xserver/drm_device.h"
#include "xserver/mime_service.h"
#include "xserver/app_manager_service.h"
#include "xserver/app_settings.h"
#include "xserver/media_folder_service.h"
#include "xserver/open_files_service.h"
#include "xserver/shared_text.h"
#include "xserver/launch_policy.h"
#include "xserver/sticks_service.h"
#include "xserver/files_service.h"
#include "xserver/audio_service.h"
#include "xserver/storage_service.h"
#include "xserver/update_service.h"
#include "xserver/automation_service.h"
#include "xserver/system_service.h"
#include "xserver/network_service.h"
#include "xserver/vpn_service.h"
#include "xserver/screenshot_service.h"
#include "xserver/dev_capture.h"
#include "xserver/headless_service.h"
#include "xserver/login_service.h"
#include "xserver/lock_service.h"
#include "xserver/idle_service.h"
#include "xserver/terminal_service.h"
#include "xserver/pkg_signing_service.h"
#include "xserver/remote_desktop_service.h"
#include "xserver/clock_service.h"
#include "xserver/config_service.h"
#include "xserver/clipboard_service.h"
#include "xserver/notification_service.h"
#include "xserver/portal_service.h"
#include "xserver/print_service.h"
#include "xserver/sharing_service.h"
#include "xserver/hardware_service.h"
#include "xserver/power_service.h"
#include "xserver/backlight_service.h"
#include "xserver/bluetooth_service.h"
#include "xserver/ime_service.h"
#include "xserver/accessibility_service.h"
#include "xserver/security_context_service.h"
#include "xserver/power_profile_service.h"
#include "xserver/seat_service.h"
#include "xserver/virtual_keyboard_service.h"
#include "xserver/camera_service.h"
#include "xserver/tray_service.h"
#include "xserver/file_chooser_service.h"
#include "xserver/path_policy.h"
#include "xserver/clipboard_history_service.h"
#include "xserver/security_events_service.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/local_ai_service.h"
#include "xserver/locale_service.h"
#include "xserver/session_service.h"
#include "shared/event_log.h"
#include "xserver/netconn_service.h"
#include "xserver/mounted_vol_service.h"
#include "xserver/process_service.h"
#include "xserver/syslog_service.h"
#include "xserver/pkgupdates_service.h"
#include "xserver/install_service.h"
#include "xserver/recovery_service.h"
#include "xserver/system_mark.h"
#include "xserver/usb_service.h"
#include "xserver/smart_service.h"
#include "xserver/kmod_service.h"
#include "xserver/sysadmin_services.h"
#include "xserver/user_services.h"
#include "xserver/device_services.h"
#include "xserver/infra_services.h"
#include "xserver/personal_services.h"
#include "xserver/notif_services.h"
#include "xserver/desktop_services.h"
#include "xserver/extras_services.h"
#include "xserver/battery_health_service.h"
#include "xserver/keymap_service.h"
#include "xserver/adblock_service.h"
#include "xserver/location_service.h"
#include "xserver/kbd_backlight_service.h"
#include "xserver/energy_service.h"
#include "xserver/color_profile_service.h"
#include "xserver/dns_config_service.h"
#include "xserver/firewall_service.h"
#include "xserver/airplane_mode_service.h"
#include "xserver/dnd_service.h"
#include "xserver/nightlight_service.h"
#include "xserver/reduce_motion_service.h"
#include "xserver/wakelock_service.h"
#include "xserver/gamemode_service.h"
#include "xserver/micmute_service.h"
#include "xserver/scrolldir_service.h"
#include "xserver/gps_service.h"
#include "xserver/modem_service.h"
#include "xserver/timezone_service.h"
#include "xserver/thermal_service.h"
#include "xserver/screen_timeout_service.h"
#include "xserver/pointer_service.h"
#include "xserver/color_filter_service.h"
#include "xserver/touchpad_service.h"
#include "xserver/system_sounds_service.h"
#include "xserver/privacy_service.h"
#include "xserver/focus_mode_service.h"
#include "xserver/refresh_rate_service.h"
#include "xserver/screens_service.h"
#include "xserver/gesture_service.h"
#include "xserver/a11y_settings_service.h"
#include "xserver/proxy_service.h"
#include "xserver/savedwifi_service.h"
#include "xserver/keychain_service.h"
#include "xserver/data_helper.h"
#include "xserver/media_player_service.h"
#include "xserver/weather_service.h"
#include "xserver/disk_service.h"
#include "xserver/font_manager_service.h"
#include "xserver/fetch_broker.h"
#include "xserver/mono_audio_service.h"
#include "xserver/opt_storage_service.h"
#include "xserver/login_items_service.h"
#include "xserver/default_apps_service.h"
#include "xserver/keyboard_shortcuts_service.h"
#include "xserver/ipc_socket.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <cstring>
#include <thread>
#include <functional>
#include <deque>
#include <condition_variable>
#include <string>
#include <vector>
#include <mutex>
#include <fstream>
#include <cstdlib>
#include <unistd.h>
#include <atomic>

namespace fbx::xserver {

// Config values are user-persisted/editable; stoul throws on non-numeric input,
// which would escape the dispatch path. Parse defensively.
static uint32_t safeConfigU32(const std::string& s) noexcept {
    try { return static_cast<uint32_t>(std::stoul(s)); } catch (...) { return 0u; }
}

// Services only the trusted shell may call (see the gate in ProcessMessage).
using ServiceHandler = void (*)(const shared::XBusMessage&, std::shared_ptr<IpcSocket>) noexcept;

struct ShellOnlyService {
    const char*    name;
    ServiceHandler fn;
    // Runs commands that can take a while (rc scripts, bectl, zpool, ntpq,
    // crontab, podman, the root broker…): handled on a worker thread so the
    // compositor never freezes. Only for handlers that touch nothing but
    // files, child processes and the broker — anything using compositor,
    // input or IME state must stay false.
    bool           slow = false;
    // The same, for requests that must not overtake each other (one saves what the next reads).
    bool           in_order = false;
};

// ── Who may call what ────────────────────────────────────────────────────────
// Which services an app may address at all, and which are the shell's
// alone: xbus_policy.h (the shell-only ones change the system through the
// root broker, hold secrets, grant permissions or act on other processes).

// Services apps use, where some operations change the system or reach other
// apps: those are limited to the built-in app that needs them (identified by
// its executable, peer_identity.h — never by what it says about itself).
// Returns true if an untrusted client may make this call.
// Recovery's "Restart now": its app, on a recovery partition only (it may be on an installed system, too).
static bool recoveryMayRestart(int fd) noexcept { return systemMarked(kRecoveryMark) && peer::isOneOf(fd, {"recovery"}); }

static bool appMayCall(const shared::XBusMessage& m, int fd) noexcept {
    using namespace shared;
    std::string_view svc = m.service_name_;
    const uint32_t op = m.opcode_;
    auto is = [op](auto o) { return op == static_cast<uint32_t>(o); };
    auto from = [fd](std::initializer_list<const char*> bins) { return peer::isOneOf(fd, bins); };
    if (svc == "com.freebsdx.FileChooser")  // a Respond is the user's choice: an app
        return !is(FileChooserOpcode::Respond);   // saying it would get any file it names
    if (svc == "com.freebsdx.WebData")         // the Browser's bookmarks and history: its own
        return from({"xwebview", "browser"});
    if (svc == "com.freebsdx.LocalAi")         // (and setting it up is asked of the person)
        return from({"assistant"});
    if (svc == "com.freebsdx.MicMute")         // whether it's muted: the Assistant asks before it
        return is(MicMuteOpcode::GetState);     // listens; muting is the shell's (Quick Settings)
    if (svc == "com.freebsdx.ScreenLock")      // (turning auto-lock off is the user's to do)
        return from({"settings"});
    if (svc == "com.freebsdx.ScreenTimeout")
        return from({"settings"});
    if (svc == "com.freebsdx.A11yPanel" || svc == "com.freebsdx.A11ySettings")
        return from({"settings"});             // (apps read theirs from Accessibility's Preferences)
    if (svc == "com.freebsdx.Lock")
        return !is(LockOpcode::SetTimeout) || from({"settings"});
    if (svc == "com.freebsdx.Power")
        return is(PowerOpcode::GetPowerState) || is(PowerOpcode::GetLidPolicy) ||
               is(PowerOpcode::GetSleepTimeout) || from({"settings"}) ||
               (is(PowerOpcode::Reboot) && (from({"installer"}) || recoveryMayRestart(fd)));      // ("Restart now", once installed)
    if (svc == "com.freebsdx.Network")
        return is(NetworkOpcode::GetStatus) || from({"settings"});
    if (svc == "com.freebsdx.NightLight")
        return is(NightLightOpcode::GetState) || from({"settings"});
    if (svc == "com.freebsdx.VPN")
        return is(VpnOpcode::GetStatus) || from({"settings"});
    if (svc == "com.freebsdx.GPS")             // (where the computer is said to be: Weather and Maps)
        return op != fbx::xserver::GpsService::SetManual || from({"weather", "maps"});
    if (svc == "com.freebsdx.Modem")           // (its SIM's PIN and going online: Settings and the shell)
        return is(ModemOpcode::GetStatus) || from({"settings"});
    if (svc == "com.freebsdx.Bluetooth")
        return is(BluetoothOpcode::GetState) || is(BluetoothOpcode::ListDevices) || from({"settings"});
    if (svc == "com.freebsdx.Locale")         // the desktop's language: the user's, in Settings
        return is(LocaleOpcode::GetLocale) || from({"settings", "installer"});
    if (svc == "com.freebsdx.Seat")
        return !is(SeatOpcode::AssignOutput) || from({"settings"});
    if (svc == "com.freebsdx.Disk")
        return is(DiskOpcode::ListDisks) || is(DiskOpcode::ListPartitions) || is(DiskOpcode::ListZpools) ||
               is(DiskOpcode::GetIoStats) || from({"diskmanager"}) ||
               ((is(DiskOpcode::Format) || is(DiskOpcode::Unmount)) && from({"files"}));   // (Format…, on a stick)
    if (svc == "com.freebsdx.Process")      // what everyone runs, and ending it
        return from({"taskmanager"});
    if (svc == "com.freebsdx.Terminal")     // a session runs arbitrary commands
        return from({"terminal"}) ||        // (Code's: in the folder the user gave it, seen by it alone)
               (from({"code"}) && !is(TerminalOpcode::OpenUrl) && !is(TerminalOpcode::DetachSession));
    if (svc == "com.freebsdx.Session")      // ending the desktop: the CLI for it only; switching
        return from({"xsession"}) ||       // user also from the lock screen's button
               (is(DesktopSessionOpcode::Leave) && from({"settings"})) ||
               ((is(DesktopSessionOpcode::SwitchUser) || is(DesktopSessionOpcode::Info)) && from({"lockscreen"}));
    if (svc == "com.freebsdx.AppManager")   // (Settings > Apps lists, resets and uninstalls)
        return is(AppManagerOpcode::Install) || is(AppManagerOpcode::Inspect) ? from({"settings"})
             : is(AppManagerOpcode::Uninstall) || is(AppManagerOpcode::Reset) || is(AppManagerOpcode::ListAll) ||
                       is(AppManagerOpcode::OpenData)
                   ? from({"settings"})
                   : true;
    if (svc == "com.freebsdx.AppSettings")  // (its own: which app goes by its executable)
        return is(AppSettingsOpcode::Shown) ? false : !is(AppSettingsOpcode::ResetAll) || from({"settings"});
    if (svc == "com.freebsdx.MediaFolder")  // a folder of the user's, to the players and Image Viewer; whose: Settings
        return is(MediaFolderOpcode::List) || is(MediaFolderOpcode::Revoke) ? from({"settings"})
                                                                            : from({"musicplayer", "videoplayer", "imageviewer", "code"});
    if (svc == "com.freebsdx.OpenFiles")       // (its own list; whose others are, and giving: the shell)
        return is(OpenFilesOpcode::Now);
    if (svc == "com.freebsdx.Timezone")        // (every app's clock follows it)
        return is(TimezoneOpcode::GetTZ) || from({"settings"});
    if (svc == "com.freebsdx.MIME")            // what opens what is the user's to say: in Settings,
        return !is(MimeOpcode::SetDefaultHandler) || from({"settings", "files"});   // or Open with's "Always" (#39)
    if (svc == "com.freebsdx.Sticks")          // what's plugged in, and opening or ejecting it
        return from({"files", "diskmanager", "recovery"});      // (Recovery copies files to one)
    if (svc == "com.freebsdx.PackageSigning")  // a key decides which packages are trusted
        return is(PackageSigningOpcode::ListKeys) || is(PackageSigningOpcode::GetPolicy) ||
               from({"settings"});
    if (svc == "com.freebsdx.Configuration")   // screen lock, firewall, location… settings
        return op == 0x01 /* GetValue */ || from({"settings"});
    // The compositor is outside every sandbox: what it opens because an app named
    // the path, that app could read or write without any sandbox. So each of these
    // is for the one built-in app it belongs to; others use the file picker.
    if (svc == "com.freebsdx.Files")           // moves, copies and deletes
        return from({"files"}) ||
               ((is(FilesOpcode::ArchiveList) || is(FilesOpcode::Answer) || is(FilesOpcode::Cancel) ||
                 (is(FilesOpcode::Start) && [&] {
                     FilesJob j{};
                     std::memcpy(&j, m.payload_, sizeof(j));
                     return j.verb_ == FilesVerb::Pack || j.verb_ == FilesVerb::Unpack || j.verb_ == FilesVerb::Undo;
                 }())) && from({"archive"}));
    if (svc == "com.freebsdx.Portal")          // folders by name, ZFS snapshots and rollback
        return from({"files"});
    if (svc == "com.freebsdx.Weather")         // (a place asked for goes out to wttr.in)
        return is(WeatherOpcode::GetCurrent) || is(WeatherOpcode::GetForecast) || from({"weather"});
    if (svc == "com.freebsdx.Clock") {         // (the lock screen puts off what rings, or ends it)
        ClockAct a{};
        std::memcpy(&a, m.payload_, sizeof(a));
        return from({"clock"}) || ((is(ClockOpcode::Ringing) || (is(ClockOpcode::Act) && (a.action_ == ClockAction::Snooze || a.action_ == ClockAction::Stop))) && from({"lockscreen"}));
    }
    // The user's events and the people they know: the apps that are for them, not
    // any app that asks (on phones and macOS an app is asked about before it gets
    // either). The Assistant reads the days and adds what the user asked for, after
    // asking them, and moves or deletes only what it added; Mail finds an address by name as one is typed.
    if (svc == "com.freebsdx.Calendar")
        return from({"calendar"}) ||
               ((is(CalendarOpcode::ListEvents) || is(CalendarOpcode::AddEvent) || is(CalendarOpcode::UpdateEvent) ||
               is(CalendarOpcode::DeleteEvent)) && from({"assistant"}));   // (only what it added, a move only: CalendarService)
    if (svc == "com.freebsdx.Contacts")
        return from({"contacts"}) || (is(ContactsOpcode::Search) && from({"mail"}));
    if (svc == "com.freebsdx.Wallpaper")       // decodes the file it's given, and changes the desktop
        return is(WallpaperOpcode::GetWallpaper) || is(WallpaperOpcode::GetWorkspaceWallpaper) ||
               from({"settings"});
    if (svc == "com.freebsdx.Sharing")         // this computer's folders, for other computers to open
        return from({"files", "settings"});
    if (svc == "com.freebsdx.Print")           // (Answer is the user's, in the shell's print window)
        return is(PrintSpoolerOpcode::ListPrinters) || is(PrintSpoolerOpcode::Ask) || is(PrintSpoolerOpcode::Submit) ||
               ((is(PrintSpoolerOpcode::Find) || is(PrintSpoolerOpcode::Add) || is(PrintSpoolerOpcode::Remove) ||
                 is(PrintSpoolerOpcode::AddAddress)) && from({"settings"}));
    return true;
}

// Runtime permissions (camera, microphone, screen capture). The app is
// identified by its executable, never by its self-declared XAPP_ID (an app
// could otherwise claim another app's grants), and an installed app is gated
// whether or not it has entered its sandbox yet — apps make their first calls
// from on_init, before cap_enter(), which used to skip the gate entirely.
// Undecided → the request is held and the user is asked (consent_broker.h);
// the answer replays it. The shell, and unrecognised unsandboxed clients (the
// Wayland bridge relaying a screencast), aren't gated.
enum class Gate { Allow, Deny, Held };
static Gate gatePermission(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg,
                           PermissionStore::Capability cap, const char* what) noexcept {
    if (client->isTrusted()) return Gate::Allow;
    const std::string app = verifiedAppId(client->fd());
    if (app.empty()) {
        // Not a recognised app. Only the Wayland bridge, relaying a Wayland
        // client's screencast, is let through; any other program (sandboxed
        // or not: being outside the sandbox used to mean "allowed") is refused.
        if (peer::isOneOf(client->fd(), {"xwayland-bridge"})) return Gate::Allow;
        SecurityEventsService::record("perm-deny", client->appId(), std::string(what) + " (unknown app)", false);
        return Gate::Deny;
    }
    if (AppSandboxService::isAllowed(app, cap)) return Gate::Allow;
    if (!AppSandboxService::decided(app, cap)) {
        std::string name = app;
        for (const auto& a : installedApps()) if (a.id == app) name = a.name;
        consent::hold(app, name, cap, client, msg);
        return Gate::Held;
    }
    SecurityEventsService::record("perm-deny", app, what, false);
    return Gate::Deny;
}

// Hand a request to a worker thread, for handlers that only run a command
// (sockstat, kldstat, usbconfig…) and reply: on the event loop they held up
// rendering and input for up to ~0.8 s each (the "slow XBus handler" lines),
// long enough for page-flip completions to go unread. Same rules as the
// table's slow flag: nothing that touches compositor, input or IME state.
static void onWorker(ServiceHandler fn, const shared::XBusMessage& msg,
                     std::shared_ptr<IpcSocket> client) noexcept {
    try {
        aside([fn, m = msg, client] { fn(m, client); });
    } catch (...) {
        fn(msg, client);                  // no thread to be had: do it here
    }
}

// One worker thread that runs its jobs strictly in arrival order. For a
// service whose requests must not overtake each other: a brightness slider
// drag sends Set 50, 60, 70 — on separate threads they could land 70, 60 and
// leave the screen at 60.
class SerialWorker {
public:
    void post(std::function<void()> job) noexcept {
        try {
            {
                std::lock_guard<std::mutex> lk(mu_);
                jobs_.push_back(std::move(job));
                if (!started_) {
                    aside([this] { run(); });
                    started_ = true;
                }
            }
            cv_.notify_one();
        } catch (...) {
            // No memory: never throw into the loop.
        }
    }

private:
    void run() noexcept {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return !jobs_.empty(); });
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            job();
        }
    }

    std::mutex                        mu_;
    std::condition_variable           cv_;
    std::deque<std::function<void()>> jobs_;
    bool                              started_ = false;
};

static SerialWorker& camera_worker = *new SerialWorker;   // opening a camera, and ffmpeg, can take seconds
// Services whose requests run commands or wait on another daemon, seen in the "slow XBus
// handler" lines (up to 0.7 s each): each on its own worker, in order. They touch
// nothing of the compositor's, input's or the IME's: who may call is decided here first.
static SerialWorker& disk_worker      = *new SerialWorker;   // geom, gpart, zpool (ListZpools: 0.7 s)
static SerialWorker& network_worker   = *new SerialWorker;   // wpa_cli and ifconfig (GetStatus: 90 ms)
static SerialWorker& bluetooth_worker = *new SerialWorker;   // xblued, or hccontrol (GetState: 70 ms)
static SerialWorker& password_worker  = *new SerialWorker;   // the lock screen's (Unlock: 280 ms)
static SerialWorker& install_worker   = *new SerialWorker;   // xinstalld lists the disks; its answers in order
static SerialWorker& recovery_worker  = *new SerialWorker;   // xrecoverd brings a pool in, and checks a password
static SerialWorker& syslog_worker    = *new SerialWorker;   // /var/log/messages, read whole
static SerialWorker& packages_worker  = *new SerialWorker;   // pkg, and the root service (110 ms)
static SerialWorker& mixer_worker     = *new SerialWorker;   // the volume, read from the sound chip's mixer (0.4 s)
// The battery, from the laptop's embedded controller, which can keep the reader waiting
// (Power GetPowerState: 51 ms, the processor idle, on the ZenBook 2026-12-31).
static SerialWorker& battery_worker   = *new SerialWorker;
// Every app's folder read, or a small file saved: that waits for the disk (0.5 s on a busy one).
static SerialWorker& files_worker     = *new SerialWorker;

// (Who asks is checked before a handler is called, whichever it is.)
static void toDataHelper(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    DataHelper::handleMessage(msg, client, {});
}

static const ShellOnlyService* shellOnlyService(const char* name) noexcept {
    static constexpr ShellOnlyService kTable[] = {
        {"com.freebsdx.Services", &RcServicesService::handleMessage, true},
        // Writes /etc/hosts through the broker; downloads its list (slow).
        {"com.freebsdx.AdBlock",  &AdBlockService::handleMessage, true},
        {"com.freebsdx.Jails",    &JailsService::handleMessage, true},
        {"com.freebsdx.BootEnv",  &BootEnvService::handleMessage, true},
        {"com.freebsdx.NTP",      &NtpService::handleMessage, true},
        {"com.freebsdx.CronJobs", &CronJobsService::handleMessage, true},
        {"com.freebsdx.SshKeys",  &toDataHelper},
        // The root broker's account.* (a wrong password waits 2 s there): off the loop.
        {"com.freebsdx.Accounts", &AccountsService::handleMessage, true},
        {"com.freebsdx.Captures", &CapturesService::handleMessage},
        {"com.freebsdx.EnvVars",  &toDataHelper},
        {"com.freebsdx.RemoteLogin",  &RemoteLoginService::handleMessage, true},
        {"com.freebsdx.InputDevice",  &InputDeviceService::handleMessage},
        {"com.freebsdx.NetworkShare",    &NetworkShareService::handleMessage, true},
        {"com.freebsdx.Totp",            &TotpService::handleMessage},
        {"com.freebsdx.Reminder",        &toDataHelper},
        {"com.freebsdx.TextReplacement", &toDataHelper},
        {"com.freebsdx.NotifSchedule",   &NotifScheduleService::handleMessage},
        {"com.freebsdx.NotifSound",      &NotifSoundService::handleMessage},
        {"com.freebsdx.Backup",          &BackupService::handleMessage},
        {"com.freebsdx.GameController",  &GameControllerService::handleMessage, true},
        {"com.freebsdx.AudioEq",         &AudioEqService::handleMessage},
        {"com.freebsdx.InputMethod",     &InputMethodService::handleMessage},
        {"com.freebsdx.Downloads",       &DownloadsService::handleMessage},
        {"com.freebsdx.AppTimeLimit",    &AppTimeLimitService::handleMessage},
        {"com.freebsdx.SecurityKey",     &SecurityKeyService::handleMessage, true},
        {"com.freebsdx.FileSync",        &FileSyncService::handleMessage, true},
    };
    for (const auto& e : kTable)
        if (std::strcmp(name, e.name) == 0) return &e;
    return nullptr;
}

// ─── DnD state ───────────────────────────────────────────────────────────────

static DnDDragState g_dnd;
// Something long about to be dragged, as its parts come: whose, and what so far.
static std::weak_ptr<IpcSocket> g_dnd_parts_of;
static std::string g_dnd_parts;

DnDDragState& GetDnDState() noexcept { return g_dnd; }
void          ClearDnDState() noexcept { g_dnd = {}; }

void DnDSendToClient(std::shared_ptr<IpcSocket> client,
                     shared::DnDOpcode opcode,
                     float x, float y,
                     const char* mime_type,
                     const char* data,
                     int fd) noexcept {
    if (!client) return;
    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.DnD",
                 sizeof(msg.service_name_) - 1);
    if (data && std::strlen(data) >= sizeof(shared::DnDEvent::data_)) {
        msg.opcode_ = static_cast<uint32_t>(shared::DnDOpcode::Part);
        shared::eachPart(data, [&](const shared::DnDPart& p) {
            std::memcpy(msg.payload_, &p, sizeof(p));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
        });
        data = nullptr;
    }
    msg.opcode_ = static_cast<uint32_t>(opcode);

    shared::DnDEvent ev{};
    ev.x_ = x;
    ev.y_ = y;
    if (mime_type) std::strncpy(ev.mime_type_, mime_type, sizeof(ev.mime_type_) - 1);
    if (data)      std::strncpy(ev.data_,      data,      sizeof(ev.data_)      - 1);
    std::memcpy(msg.payload_, &ev, sizeof(ev));

    (void)client->sendSurely(
        {reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)}, false, fd);
}

UniqueFd DnDOpenDropped(const DnDDragState& drag) noexcept {
    if (!drag.from_files || std::strncmp(drag.mime_type, "text/uri-list", sizeof(drag.mime_type)) != 0) return {};
    try {
        // Files shows the home folder and /tmp; nothing outside them, links included.
        const std::string path = pathpolicy::resolveWithin(drag.data, {std::getenv("HOME"), "/tmp"});
        if (path.empty()) return {};
        std::string error;
        UniqueFd fd = FileChooserService::openPicked(path.c_str(), /*save=*/false, error);
        if (!fd) std::cerr << "[DnD] the dropped file can't be opened: " << error << "\n";
        return fd;
    } catch (...) { return {}; }
}

// ─── Dispatcher statics ───────────────────────────────────────────────────────

XBusDispatcher::SessionEndCallback  XBusDispatcher::session_end_cb_  = nullptr;
XBusDispatcher::CursorShapeCallback XBusDispatcher::cursor_shape_cb_ = nullptr;
XBusDispatcher::RedrawCallback      XBusDispatcher::redraw_cb_       = nullptr;
XBusDispatcher::RaiseCallback       XBusDispatcher::raise_cb_        = nullptr;
XBusDispatcher::WindowCallback      XBusDispatcher::window_cb_       = nullptr;
XBusDispatcher::WorkspaceCallback   XBusDispatcher::workspace_cb_    = nullptr;
XBusDispatcher::AskToCloseCallback  XBusDispatcher::ask_to_close_cb_ = nullptr;
XBusDispatcher::LeaveCallback       XBusDispatcher::leave_cb_        = nullptr;

static std::vector<std::weak_ptr<IpcSocket>> g_active_clients;
static std::mutex g_clients_mutex;
// Dark by default: the shell and the apps are designed dark, and themed text
// (the light theme's dark text) was invisible on them. A saved choice
// (the desktop folder's theme, LoadTheme) still wins.
static bool g_dark_mode  = true;
static int  g_accent_idx = 0; // 0=Blue, 1=Purple, 2=Orange

static std::string GetThemeConfigPath() {
    return fbx::shared::appdata::desktop("theme");
}

void LoadTheme() {
    std::ifstream f(GetThemeConfigPath());
    if (f.is_open()) {
        int dark = 0, accent = 0;
        f >> dark >> accent;
        g_dark_mode  = (dark != 0);
        g_accent_idx = (accent >= 0 && accent <= 2) ? accent : 0;
    }
}

void SaveTheme() {
    (void)replaceFile(GetThemeConfigPath(), (g_dark_mode ? "1 " : "0 ") + std::to_string(g_accent_idx));
}

// Who hears about presented frames. Checked once, when it connects: this goes out
// every frame, so it can't look the peer up each time.
static std::weak_ptr<IpcSocket> g_present_feedback_client;

void RegisterClientForBroadcast(std::shared_ptr<IpcSocket> client) {
    const bool is_bridge = peer::isOneOf(client->fd(), {"xwayland-bridge"});
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        g_active_clients.push_back(client);
        if (is_bridge) g_present_feedback_client = client;
    }
    if (is_bridge) ClipboardService::greetBridge();
}

std::vector<pid_t> PidsOfApp(const std::string& id) noexcept {
    std::vector<pid_t> out;
    if (id.empty()) return out;
    // Who they are is looked for without the lock: it can read every app's manifest, and
    // every key and frame waits for that lock.
    std::vector<std::shared_ptr<IpcSocket>> clients;
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        for (const auto& weak : g_active_clients)
            if (auto client = weak.lock()) clients.push_back(std::move(client));
    }
    for (const auto& client : clients)
        if (verifiedAppId(client->fd()) == id)
            if (const pid_t p = peer::pid(client->fd()); p > 1 && p != ::getpid()
                && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    return out;
}

void FlushUnsentToClients() noexcept {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    for (const auto& weak : g_active_clients)
        if (auto client = weak.lock(); client && client->hasUnsent()) (void)client->flushUnsent();
}

void BroadcastThemeChanged() {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    shared::InputMessage theme_msg{
        .type_    = shared::InputEventType::ThemeChanged,
        .value_a_ = g_dark_mode ? 1 : 0,
        .value_b_ = g_accent_idx,  // accent index piggybacked here
    };
    std::span<const uint8_t> payload_span(reinterpret_cast<const uint8_t*>(&theme_msg), sizeof(theme_msg));
    for (auto it = g_active_clients.begin(); it != g_active_clients.end();) {
        if (auto client = it->lock()) { (void)client->sendSurely(payload_span); ++it; }
        else it = g_active_clients.erase(it);
    }
}

void InjectInputAction(const shared::InputMessage& input_msg) {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    std::span<const uint8_t> payload_span(reinterpret_cast<const uint8_t*>(&input_msg), sizeof(input_msg));
    for (auto it = g_active_clients.begin(); it != g_active_clients.end();) {
        if (auto client = it->lock()) { (void)client->sendSurely(payload_span); ++it; }
        else it = g_active_clients.erase(it);
    }
}

static void broadcastXBusMsg(const shared::XBusMessage& msg) noexcept {
    // Helper: send an XBusMessage to all registered broadcast clients
    std::span<const uint8_t> span(reinterpret_cast<const uint8_t*>(&msg), sizeof(msg));
    for (auto it = g_active_clients.begin(); it != g_active_clients.end();) {
        if (auto client = it->lock()) { (void)client->sendSurely(span); ++it; }
        else it = g_active_clients.erase(it);
    }
}

void BroadcastWorkspaceChanged(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    shared::XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.Shell", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::WorkspaceChanged);
    shared::WorkspaceChangedPayload payload{ .index_ = index };
    std::memcpy(msg.payload_, &payload, sizeof(payload));
    broadcastXBusMsg(msg);
}

bool SendToShell(const shared::XBusMessage& to_shell);
// Where a window snapped by the shell goes (#38): the compositor's (compositor_snap.cc),
// so the services can be built without it (tests, fuzzing).
void (*g_snap_placed)(const shared::SnapPlace&) = nullptr;
// The second taskbar's Start button: the compositor's (compositor_input.cc) opens Start.
void (*g_open_start)() = nullptr;
static void tellShell(shared::ShellOpcode op, const void* with, size_t size) {
    shared::XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.Shell", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(op);
    if (size) std::memcpy(msg.payload_, with, size);
    (void)SendToShell(msg);
}

void SendSwitcherAt(uint32_t surface_id) { tellShell(shared::ShellOpcode::SwitcherUpdate, &surface_id, sizeof(surface_id)); }
void SendSwitcherEnd() { tellShell(shared::ShellOpcode::SwitcherDismiss, nullptr, 0); }
void SendDesktopPressed() { tellShell(shared::ShellOpcode::DesktopPressed, nullptr, 0); }
static std::atomic<bool> g_all_windows{false};
void SendAllWindows(bool open) {
    g_all_windows = open;
    const uint32_t on = open ? 1u : 0u;
    tellShell(shared::ShellOpcode::AllWindows, &on, sizeof(on));
}
bool AllWindowsShown() noexcept { return g_all_windows; }

// Only if it changed since: asked each frame.
void RebuildAndBroadcastWindowList(const WindowStack* stack, bool again) {
    if (!stack) return;
    static std::vector<shared::WindowRow> told;
    static uint32_t list = 0;
    std::vector<shared::WindowRow> rows;
    const bool groups_on = ConfigService::get("snap.groups", "1") != "0";
    const auto windows = stack->allWindows();
    const auto client_of = [](const Window* w) {
        const auto it = compositor::g_surface_clients.find(w->surface_id_);
        return it == compositor::g_surface_clients.end() ? std::shared_ptr<IpcSocket>{} : it->second;
    };
    const auto front = std::ranges::find_if(windows, [](const Window* w) { return !w->is_minimized_; });
    FileChooserService::windowsNow(front == windows.end() ? 0 : (*front)->surface_id_, front == windows.end() ? nullptr : client_of(*front),
                                   [&](const std::shared_ptr<IpcSocket>& c) { return std::ranges::any_of(windows, [&](const Window* w) { return client_of(w) == c; }); });
    for (const Window* w : windows) {
        shared::WindowRow r{};
        r.index_ = static_cast<uint32_t>(rows.size());
        r.window_ = r.surface_id_ = w->surface_id_;       // (each has the one surface, so far)
        r.minimized_ = w->is_minimized_ ? 1u : 0u;
        r.desk_ = w->desk_;
        r.badge_ = static_cast<uint16_t>(std::min(w->badge_, shared::kMostBadge));
        r.screen_ = static_cast<uint8_t>(std::min<uint32_t>(w->output_idx_, 255));
        const bool geom = w->geom_w_ > 0 && w->geom_h_ > 0;
        const auto side = [](float v) { return static_cast<uint16_t>(std::clamp(v, 1.0f, 65535.0f)); };
        r.w_ = side(geom ? static_cast<float>(w->geom_w_) : w->target_size_.width_);
        r.h_ = side(geom ? static_cast<float>(w->geom_h_) : w->target_size_.height_);
        std::strncpy(r.app_, w->app_.c_str(), sizeof(r.app_) - 1);
        size_t n = std::min(w->title_.size(), sizeof(r.title_) - 1);     // (not through a letter)
        while (n && n < w->title_.size() && (static_cast<unsigned char>(w->title_[n]) & 0xC0) == 0x80) --n;
        std::memcpy(r.title_, w->title_.data(), n);
        // Snapped with others (#38): the taskbar shows them as one, unless that's off.
        if (w->snap_group_ && stack->groupSize(w->snap_group_) > 1 && groups_on) {
            r.snap_group_ = w->snap_group_;
            r.snap_layout_ = w->snap_layout_;
            r.snap_zone_ = w->snap_zone_;
        }
        rows.push_back(r);
    }
    for (auto& r : rows) r.count_ = static_cast<uint32_t>(rows.size());
    if (!again && rows.size() == told.size() && (rows.empty() || std::memcmp(rows.data(), told.data(), rows.size() * sizeof(rows[0])) == 0)) return;
    told = rows;
    ++list;
    if (rows.empty()) {
        shared::WindowRow none{};
        none.list_ = list;
        tellShell(shared::ShellOpcode::WindowRows, &none, sizeof(none));
    }
    for (auto& r : rows) {
        r.list_ = list;
        tellShell(shared::ShellOpcode::WindowRows, &r, sizeof(r));
    }
}

void BroadcastXBusMessage(const shared::XBusMessage& msg) {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    broadcastXBusMsg(msg);
}

// A file being opened is the user's business: the shell acts on it, and only the
// app it's for may hear (a running window can load it). Which app is checked by
// its executable; sending it to everyone told every app what was being opened.
// A message passed on, or sent unasked, is nobody's answer. The number an app gave its
// own request could be one the receiver is waiting for, which then took the message
// for that answer (the Browser's "Open in Chromium" did nothing).
static shared::XBusMessage unasked(shared::XBusMessage msg) {
    msg.transaction_id_ = 0;
    return msg;
}

// (`path_fd`: the path, in shared memory, where it doesn't fit in the message.)
static void sendLaunchWithFile(const shared::XBusMessage& from_app, int path_fd) {
    const shared::XBusMessage msg = unasked(from_app);
    shared::ShellLaunchRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    req.app_id_[sizeof(req.app_id_) - 1] = '\0';
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    for (const auto& weak : g_active_clients) {
        auto client = weak.lock();
        if (client && (client->isTrusted() || verifiedAppId(client->fd()) == req.app_id_))
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)}, false, path_fd);
    }
}

// An app asks for another (launch_policy.h). What's checked is what goes on: the text beside a
// message is the app's own memory, and it could change after the look at it.
static void launchForApp(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, int path_fd) {
    std::string who;
    for (const char* name : launch_policy::kAskers) if (peer::isOneOf(client->fd(), {name})) who = name;
    // (A program that's no app and in no sandbox, as xopen in the Terminal, is the person's own:
    // it could run the app itself.)
    const std::string id = verifiedAppId(client->fd());
    if (client->isTrusted() || who == "files" || (who.empty() && id.empty() && !client->isSandboxed()))
        return sendLaunchWithFile(msg, path_fd);

    shared::ShellLaunchRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    const std::string app = wireString(req.app_id_);
    std::string what = wireString(req.file_path_);
    const bool beside = what.empty() && path_fd >= 0;
    if (beside) {
        const auto text = fromShared(path_fd, 8192);
        if (!text) return;
        what = text->substr(0, text->find('\0'));
    }
    const auto attachment = [](std::string_view file) {
        const std::string out = shared::appdata::dataDir("com.freebsdx.mail") + "/mail/opened";
        return !pathpolicy::resolveWithin(std::string(file), {out.c_str()}).empty();
    };
    if (!launch_policy::may(who, app, what, attachment)) {
        std::cerr << "[XBusDispatcher] DENIED: LaunchWithFile of " << app << " by " << (id.empty() ? "a sandboxed program" : id) << "\n";
        return;
    }
    const UniqueFd checked = beside ? toShared(what) : UniqueFd{};
    if (beside && !checked) return;
    sendLaunchWithFile(msg, checked.get());
}

bool SendToShell(const shared::XBusMessage& to_shell) {
    const shared::XBusMessage msg = unasked(to_shell);
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    bool sent = false;
    for (const auto& weak : g_active_clients) {
        auto client = weak.lock();
        if (client && client->isTrusted()) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
            sent = true;
        }
    }
    return sent;
}

// Only the Wayland bridge paces anything by this. Sent to everyone it would wake
// every app on every frame, and tell each of them when the others draw.
void SendPresentFeedback(const shared::PresentFeedback& fb) {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    if (auto client = g_present_feedback_client.lock())
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&fb), sizeof(fb)});
}

void tellClipboardChanged(const IpcSocket* by, bool picture) {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    std::strncpy(m.service_name_, "com.freebsdx.Clipboard", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::ClipboardOpcode::Changed);
    const uint32_t is = picture ? 1u : 0u;
    std::memcpy(m.payload_, &is, sizeof(is));
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    if (const auto bridge = g_present_feedback_client.lock(); bridge && bridge.get() != by)
        (void)bridge->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

// The app has a window: to the front with it, and the app is told what to show.
bool XBusDispatcher::openHere(const shared::OpenHere& o, WindowStack* stack) {
    const std::string app = wireString(o.app_);
    constexpr std::string_view kOurs = "com.freebsdx.";
    std::shared_ptr<IpcSocket> to;
    uint32_t sid = 0;
    for (const auto& [id, sock] : compositor::g_surface_clients) {
        // (The desktop's icons are Files too, but no window of it: with none open, a stick's
        // "Show Files" went to them and nothing was seen to happen.)
        if (id == shared::kDesktopSurfaceId || id < sid || !sock || sock->isTrusted() || compositor::g_subsurface_ids.contains(id) || compositor::g_layer_surface_ids.contains(id)) continue;
        const std::string exe = peer::executable(sock->fd());
        if (exe.empty() || (exe != app && !(app.starts_with(kOurs) && peer::isBuiltin(exe, app.substr(kOurs.size()))))) continue;
        to = sock;
        sid = id;
    }
    if (!to || !stack) return false;
    stack->raiseToFocus(sid);
    if (raise_cb_) raise_cb_(sid);
    RebuildAndBroadcastWindowList(stack);
    shared::XBusMessage m{};
    std::strncpy(m.service_name_, "com.freebsdx.Shell", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::OpenHere);
    std::memcpy(m.payload_, &o, sizeof(o));
    return to->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}).has_value();
}

XBusResult XBusDispatcher::ProcessMessage(std::shared_ptr<IpcSocket> client, const std::span<const uint8_t>& data, UniqueFd& fd_opt, VulkanCompositor* comp, WindowStack* stack, bool has_focus, DrmDevice* drm) noexcept {
    if (data.size() < sizeof(shared::XBusMessage)) return {false, std::nullopt};
    const auto* msg = reinterpret_cast<const shared::XBusMessage*>(data.data());
    if (msg->magic_ != shared::XBUS_MAGIC) return {false, std::nullopt};
    if (!xbus_policy::wellFormed(*msg)) {   // before any strcmp on the name
        std::cerr << "[XBusDispatcher] DENIED: a service name with no end, from "
                  << (client->appId().empty() ? "unknown" : client->appId()) << "\n";
        return {true, std::nullopt};   // dropped: not to be read as another kind of message
    }

    const bool trusted = client->isTrusted(); // true only for the shell (surface 999)

    // A request held for a first-use permission answer is replayed through
    // here, with the compositor and window stack of the latest call.
    static VulkanCompositor* s_comp = nullptr;
    static WindowStack*      s_stack = nullptr;
    if (comp) s_comp = comp;
    if (stack) s_stack = stack;
    static const bool replay_set = [] {
        consent::setReplay([](std::shared_ptr<IpcSocket> c, const shared::XBusMessage& m) {
            UniqueFd none;
            (void)XBusDispatcher::ProcessMessage(c, {reinterpret_cast<const uint8_t*>(&m), sizeof(m)},
                                                 none, s_comp, s_stack);
        });
        return true;
    }();
    (void)replay_set;

    // Automation injects input and reads pixels: the test harness's, or the
    // shell's — never an arbitrary app's on a live seat.
    if (std::strcmp(msg->service_name_, "com.freebsdx.Automation") == 0) {
        if (!trusted && !HeadlessService::isHeadless()) {
            std::cerr << "[XBusDispatcher] DENIED: com.freebsdx.Automation on a live seat\n";
            return {true, std::nullopt};
        }
        auto injected = AutomationService::ProcessMessage(client, *msg, comp, stack);
        return {true, injected};
    }

    // Fetch has its own policy (per-app host allowlist, provider identity).
    if (std::strcmp(msg->service_name_, "com.freebsdx.Fetch") == 0) {
        FetchBroker::ProcessMessage(client, *msg, fd_opt);
        return {true, std::nullopt};
    }

    // Accessibility: any app may announce or publish its own tree, but only the
    // shell may subscribe to everyone's announcements or read another app's
    // tree — they carry what other apps' fields contain.
    if (!trusted && std::strcmp(msg->service_name_, "com.freebsdx.Accessibility") == 0 &&
        (msg->opcode_ == static_cast<uint32_t>(shared::AccessibilityOpcode::Subscribe) ||
         msg->opcode_ == static_cast<uint32_t>(shared::AccessibilityOpcode::QueryTree))) {
        std::cerr << "[XBusDispatcher] DENIED: com.freebsdx.Accessibility op " << msg->opcode_
                  << " (subscribe/query) from an app\n";
        return {true, std::nullopt};
    }
    // The Assistant's look at one window (assistant_look.h): past the apps' gate, to the
    // service, which checks that it's the Assistant and answers either way (Refused).
    if (!trusted && std::strcmp(msg->service_name_, "com.freebsdx.Screenshot") == 0 &&
        (msg->opcode_ == static_cast<uint32_t>(shared::ScreenshotOpcode::ForAssistantWhich) ||
         msg->opcode_ == static_cast<uint32_t>(shared::ScreenshotOpcode::ForAssistantCapture))) {
        ScreenshotService::getInstance().forAssistant(client, *msg);
        return {true, std::nullopt};
    }
    // xscreenshot, the developer's capture command (dev_capture.h): Screenshot is
    // the shell's, but this one capture is the command's when the user turned it on.
    if (!trusted && std::strcmp(msg->service_name_, "com.freebsdx.Screenshot") == 0 &&
        msg->opcode_ == static_cast<uint32_t>(shared::ScreenshotOpcode::Capture) &&
        peer::isOneOf(client->fd(), {"xscreenshot"})) {
        const auto answer = devcapture::decide(ConfigService::get(devcapture::kConfigKey, "0") == "1",
                                               peer::inCapabilityMode(client->fd()),
                                               LockService::isLocked() || LoginService::isGreeterActive());
        shared::ScreenshotRequest req{};
        std::memcpy(&req, msg->payload_, sizeof(req));
        req.save_path_[sizeof(req.save_path_) - 1] = '\0';
        const auto say = [client, asked = *msg](bool captured, std::string_view what) {
            shared::ScreenshotResponse resp{};
            resp.success_ = captured ? 1u : 0u;
            std::strncpy(resp.path_, std::string(what).c_str(), sizeof(resp.path_) - 1);
            std::cerr << (captured ? "[XBusDispatcher] xscreenshot: captured " : "[XBusDispatcher] xscreenshot: refused: ") + std::string(resp.path_) + "\n";
            shared::XBusMessage reply = asked;
            std::memcpy(reply.payload_, &resp, sizeof(resp));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        };
        if (answer != devcapture::Answer::Capture) {
            say(false, devcapture::why(answer));
        } else if (req.save_path_[0] != '/') {
            say(false, "the path isn't absolute");
        } else if (const std::string path = req.save_path_;
                   !ScreenshotService::getInstance().captureTo(req.output_idx_, path, [say, path](bool saved) {
                       say(saved, saved ? std::string_view(path) : "it couldn't be saved");
                   })) {
            say(false, "the capture failed");
        } else {   // never silently
            shared::NotificationPayload n{};
            n.timeout_ms_ = 3000;
            shared::personal::put(n.title_, xkit::tr("Screen captured"));
            shared::personal::put(n.message_, xkit::tr("By xscreenshot (Settings > App Permissions)"));
            std::strncpy(n.app_name_, "xscreenshot", sizeof(n.app_name_) - 1);
            NotificationService::post(n);
        }
        return {true, std::nullopt};
    }
    // (Of the shell's services, those Settings has the controls of.)
    const bool settings = !trusted && xbus_policy::settingsMayCall(*msg) && peer::isOneOf(client->fd(), {"settings"});
    // (And of those, the few the Welcome app's pages set, #41.)
    const bool welcome = !trusted && !settings && xbus_policy::welcomeMayCall(*msg) && peer::isOneOf(client->fd(), {"welcome"});
    // (And the installer's own.)
    const bool installer = !trusted && xbus_policy::installerMayCall(*msg) && peer::isOneOf(client->fd(), {"installer"});
    const bool bridge = !trusted && xbus_policy::bridgeMayCall(*msg) && peer::isOneOf(client->fd(), {"xwayland-bridge"});
    const bool recovery = !trusted && xbus_policy::recoveryMayCall(*msg) && peer::isOneOf(client->fd(), {"recovery"});
    if (!trusted && !settings && !welcome && !installer && !recovery && !bridge && (!xbus_policy::appMayAddress(msg->service_name_) || !appMayCall(*msg, client->fd()))) {
        std::cerr << "[XBusDispatcher] DENIED: " << msg->service_name_ << " op " << msg->opcode_
                  << " from an app (" << (client->appId().empty() ? "unknown" : client->appId()) << ")\n";
        SecurityEventsService::record("call-deny", client->appId(), msg->service_name_, false);
        return {true, std::nullopt};
    }

    if (std::strcmp(msg->service_name_, "com.freebsdx.Install") == 0) {
        // The installer alone, whoever else is trusted: this erases disks.
        if (!peer::isOneOf(client->fd(), {"installer"})) {
            std::cerr << "[XBusDispatcher] DENIED: com.freebsdx.Install op " << msg->opcode_ << " from another program than the installer\n";
            return {true, std::nullopt};
        }
        // (An answer may be the password's hash: its copy in the queue is scrubbed when done with.)
        const std::shared_ptr<shared::XBusMessage> m(new shared::XBusMessage(*msg),
            [](shared::XBusMessage* p) { ::explicit_bzero(p, sizeof(*p)); delete p; });
        install_worker.post([m, client] { InstallService::handleMessage(*m, client); });
        return {true, std::nullopt};
    }

    if (std::strcmp(msg->service_name_, "com.freebsdx.Recovery") == 0) {
        // The Recovery app alone, as above; the message may have a password in it.
        if (!peer::isOneOf(client->fd(), {"recovery"})) {
            std::cerr << "[XBusDispatcher] DENIED: com.freebsdx.Recovery op " << msg->opcode_ << " from another program than Recovery\n";
            return {true, std::nullopt};
        }
        const std::shared_ptr<shared::XBusMessage> m(new shared::XBusMessage(*msg),
            [](shared::XBusMessage* p) { ::explicit_bzero(p, sizeof(*p)); delete p; });
        // (How it goes is a file read: never behind a password being checked.)
        if (msg->opcode_ == static_cast<uint32_t>(shared::RecoveryOpcode::GetProgress)) RecoveryService::handleMessage(*m, client);
        else recovery_worker.post([m, client] { RecoveryService::handleMessage(*m, client); });
        return {true, std::nullopt};
    }

    shared::XBusMessage response = *msg;

    if (std::strcmp(msg->service_name_, "com.freebsdx.Audio") == 0) {
        // Microphone permission: gate capture-device enumeration for sandboxed
        // apps. (OpenStream can't yet be gated for capture specifically — it's
        // also the playback path — until AudioStreamRequest carries a direction
        // flag; tracked as a protocol follow-up.)
        // OpenInput (the microphone, through the desktop) is gated the same way.
        const bool opens = msg->opcode_ == static_cast<uint32_t>(shared::AudioOpcode::OpenInput);
        const bool chooses = msg->opcode_ == static_cast<uint32_t>(shared::AudioOpcode::SetDefaultSource);
        const bool lists = msg->opcode_ == static_cast<uint32_t>(shared::AudioOpcode::ListSources);
        // Settings lists the inputs and chooses one (its Microphone row) without being
        // asked about the microphone: it records nothing.
        const bool settings_app = (lists || chooses) && !client->isTrusted() && peer::isOneOf(client->fd(), {"settings"});
        const Gate mic = (lists && !settings_app) || opens
                       ? gatePermission(client, *msg, PermissionStore::Microphone, "microphone") : Gate::Allow;
        if (mic == Gate::Held) {
            // waiting for the user's answer — replayed then
        } else if (chooses && !client->isTrusted() && !settings_app) {
            // Which input everyone records from is the user's (Settings), not an app's.
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(msg), sizeof(*msg)});
        } else if (mic == Gate::Deny) {
            shared::XBusMessage resp = *msg;          // empty page reply / refused
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            if (opens) {
                shared::AudioInputReply r{};
                r.status_ = static_cast<uint32_t>(shared::AudioInputStatus::Denied);
                std::memcpy(resp.payload_, &r, sizeof(r));
            } else {
                shared::AudioDevicePage pg{};
                std::memcpy(resp.payload_, &pg, sizeof(pg));
            }
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::AudioOpcode::GetVolume)) {
            // Opening the mixer waits for the sound chip, up to 0.4 s in daily use.
            mixer_worker.post([m = *msg, client] {
                UniqueFd none;
                AudioService::getInstance().ProcessMessage(client, m, none);
            });
        } else {
            AudioService::getInstance().ProcessMessage(client, *msg, fd_opt);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Storage") == 0) {
        // Untrusted apps may read but not write storage
        if (trusted || msg->opcode_ == 0x01 /* ReadFile */) {
            aside([m = *msg, client] { StorageService::ProcessMessage(client, m); });
        } else {
            std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted Storage write (opcode "
                      << msg->opcode_ << ")\n";
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Update") == 0) {
        // System update is shell-only
        if (trusted) UpdateService::ProcessMessage(client, *msg);
        else std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted Update service\n";
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Session") == 0) {
        // (Only xsession gets here: appMayCall.) Answered first, then ended.
        const bool restart = msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::Restart);
        if (restart || msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::Stop)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            if (session_end_cb_) session_end_cb_(restart);
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::SignOut)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            fbx::event::info("Sign out asked for");
            SessionService::signOut();
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::AskToClose)) {
            shared::DesktopCloseRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            const shared::DesktopCloseReply r = trusted && ask_to_close_cb_ ? ask_to_close_cb_(req.begin_ != 0) : shared::DesktopCloseReply{};
            std::memcpy(response.payload_, &r, sizeof(r));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::Leave)) {
            shared::DesktopLeave leave{};
            std::memcpy(&leave, msg->payload_, sizeof(leave));
            leave.taken_ = leave_cb_ && leave_cb_(leave) ? 1u : 0u;
            std::memcpy(response.payload_, &leave, sizeof(leave));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::SwitchUser)) {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            fbx::event::info("Switch user asked for");
            SessionService::switchUser();
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::DesktopSessionOpcode::Info)) {
            SessionService::info([response, client](bool can, uint32_t others) mutable {
                shared::DesktopSessionInfo info{};
                info.can_switch_ = can ? 1u : 0u;
                info.others_ = others;
                std::memcpy(response.payload_, &info, sizeof(info));
                (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            });
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.System") == 0) {
        if (msg->opcode_ == 0x02) {
            // Powers the computer off: for the shell, and Settings (which ask first)
            if (trusted || peer::isOneOf(client->fd(), {"settings"})) PowerService::leave(PowerService::Leave::Off);
            else std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted System/Shutdown\n";
        } else {
            SystemService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Network") == 0) {
        network_worker.post([m = *msg, client] { NetworkService::ProcessMessage(client, m); });
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.VPN") == 0) {
        // Reads are open to all apps; tunnel and config writes denied to sandboxed clients.
        // These "no writes from apps" gates (every client but the trusted
        // shell; sandboxed or not) admit the built-in app
        // that owns the setting (by executable, peer_identity.h): every app is
        // sandboxed, so Settings could never change VPN, Bluetooth, brightness,
        // power, display, screen saver, lock or theme settings.
        const bool is_write = (msg->opcode_ >= static_cast<uint32_t>(shared::VpnOpcode::Connect));
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted VPN write\n";
        } else {
            VpnService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Calendar") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Clock") == 0) {
        ClockService::handleMessage(*msg, client);
        return {true};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.RemoteDesktop") == 0) {
        const bool is_write =
            msg->opcode_ >= static_cast<uint32_t>(shared::RemoteDesktopOpcode::Enable) &&
            msg->opcode_ <= static_cast<uint32_t>(shared::RemoteDesktopOpcode::SetPassword);
        // (Nor may any app take "require encryption" off: a viewer's password would then cross the network in the clear.)
        const bool is_setting = is_write || msg->opcode_ == static_cast<uint32_t>(shared::RemoteDesktopOpcode::SetEncrypted);
        // Turning remote control on or setting its password is for the shell and
        // Settings only (sandboxing is opt-in, so checking it alone let any app
        // enable remote desktop).
        if (!trusted && is_setting && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted RemoteDesktop write\n";
        } else {
            RemoteDesktopService::ProcessMessage(client, *msg);
        }
        return {true};
    }
    // Login service (pre-session greeter)
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Login") == 0) {
        LoginService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Lock") == 0) {
        // Lock/Unlock/Register: open to lockscreen and trusted clients.
        // SetTimeout is denied to sandboxed apps.
        const bool is_write =
            msg->opcode_ == static_cast<uint32_t>(shared::LockOpcode::Lock) ||
            msg->opcode_ == static_cast<uint32_t>(shared::LockOpcode::SetTimeout);
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Lock write\n";
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::LockOpcode::Unlock)) {
            // The password takes its time to check (0.3 s, or as long as the root service is busy):
            // everything stood still for it. One after another, so that each wrong one counts.
            const std::shared_ptr<shared::XBusMessage> m(new shared::XBusMessage(*msg),
                [](shared::XBusMessage* p) { ::explicit_bzero(p, sizeof(*p)); delete p; });
            password_worker.post([m, client] { LockService::ProcessMessage(client, *m); });
        } else {
            LockService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ScreenLock") == 0) {
        ScreenLockService::handleMessage(*msg, client);   // (the shell's and Settings': appMayCall)
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Idle") == 0) {
        IdleService::handleMessage(*msg, client);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Terminal") == 0) {
        // Sandboxed apps may only attach/detach and send input to sessions
        // they own. DestroySession is denied to sandboxed clients entirely.
        const bool is_destroy =
            msg->opcode_ == static_cast<uint32_t>(shared::TerminalOpcode::DestroySession);
        if (!client->isTrusted() && is_destroy && !peer::isOneOf(client->fd(), {"terminal", "code"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Terminal DestroySession\n";
        } else {
            TerminalService::ProcessMessage(client, *msg, &fd_opt);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Screenshot") == 0) {
        // Only the shell starts or ends one, after the user's press: apps never. The
        // Assistant may look at one window, after the person's Allow (assistant_look.h):
        // the service checks that it's the Assistant.
        using SO = shared::ScreenshotOpcode;
        if (msg->opcode_ == static_cast<uint32_t>(SO::ForAssistantWhich) || msg->opcode_ == static_cast<uint32_t>(SO::ForAssistantCapture))
            ScreenshotService::getInstance().forAssistant(client, *msg);
        else if (!client->isTrusted()) std::cerr << "[XBusDispatcher] DENIED: an app asked for a capture of the screen\n";
        else ScreenshotService::getInstance().ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Configuration") == 0) {
        // All apps may read and write configuration (single-user desktop, no privilege escalation risk)
        ConfigService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Clipboard") == 0) {
        ClipboardService::ProcessMessage(client, *msg, has_focus, &fd_opt);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Notification") == 0) {
        NotificationService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Files") == 0) {
        FilesService::handleMessage(*msg, client, fd_opt.get());
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Portal") == 0) {
        PortalService::ProcessMessage(client, *msg); // path validation is inside PortalService
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Sharing") == 0) {
        SharingService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Print") == 0) {
        std::string name;
        if (msg->opcode_ == static_cast<uint32_t>(shared::PrintSpoolerOpcode::Ask)) {
            const std::string app = verifiedAppId(client->fd());
            for (const auto& a : installedApps()) if (!app.empty() && a.id == app) name = a.name;
        }
        PrintService::ProcessMessage(client, *msg, &fd_opt, has_focus, name);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Hardware") == 0) {
        // Hardware read/write is open to all local apps (backlight, volume).
        // ToggleDashboard (0x06) and destructive ops remain shell-only.
        if (trusted || msg->opcode_ != static_cast<uint32_t>(shared::HardwareOpcode::ToggleDashboard)) {
            HardwareService::ProcessMessage(client, *msg);
        } else {
            std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted Hardware/ToggleDashboard\n";
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Bluetooth") == 0) {
        const bool is_write = (msg->opcode_ >= static_cast<uint32_t>(shared::BluetoothOpcode::SetEnabled));
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Bluetooth write\n";
        } else {
            bluetooth_worker.post([m = *msg, client] { BluetoothService::ProcessMessage(client, m); });
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Backlight") == 0) {
        const bool is_write = (msg->opcode_ >= static_cast<uint32_t>(shared::BacklightOpcode::SetBrightness));
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Backlight write\n";
        } else {
            // backlight(8) runs on every request (~100 ms from the compositor):
            // off the event loop, but in order (see SerialWorker).
            // Never destroyed: its thread waits on it until the process exits.
            static SerialWorker& backlight_worker = *new SerialWorker;
            backlight_worker.post([m = *msg, client] { BacklightService::ProcessMessage(client, m); });
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Power") == 0) {
        // Reads are open to all apps; power-state transitions and policy writes
        // are denied to sandboxed (Capsicum) clients.
        const bool is_write = (msg->opcode_ >= static_cast<uint32_t>(shared::PowerOpcode::Suspend) &&
                               msg->opcode_ <= static_cast<uint32_t>(shared::PowerOpcode::SetSleepTimeout)) ||
                              msg->opcode_ == static_cast<uint32_t>(shared::PowerOpcode::RebootRecovery);
        const bool restarts = msg->opcode_ == static_cast<uint32_t>(shared::PowerOpcode::Reboot) &&
                              (peer::isOneOf(client->fd(), {"installer"}) || recoveryMayRestart(client->fd()));
        if (!client->isTrusted() && is_write && !restarts && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Power write\n";
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::PowerOpcode::GetPowerState)) {
            // (Only reads the battery and a few files: nothing of the loop's.)
            battery_worker.post([m = *msg, client] { PowerService::ProcessMessage(client, m); });
        } else {
            PowerService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Screencopy") == 0) {
        // Screen-capture permission: a sandboxed app may grab the framebuffer
        // only if the user granted it (was previously ungated — any app could
        // read the whole screen). Deny-by-default; audit refusals.
        const Gate cap_gate = msg->opcode_ == 0x01
                            ? gatePermission(client, *msg, PermissionStore::ScreenCapture, "screencapture")
                            : Gate::Allow;
        if (cap_gate == Gate::Held) {
            // waiting for the user's answer — replayed then
        }
        else if (cap_gate == Gate::Deny) {
            shared::XBusMessage resp = *msg;
            shared::ScreencopyFrameInfo fail{};   // zero dims = failure
            std::memcpy(resp.payload_, &fail, sizeof(fail));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        }
        else if (msg->opcode_ == 0x01 && comp) {
            shared::ScreencopyCaptureRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));

            auto res = comp->captureToShm(req.output_idx_);
            shared::XBusMessage resp = *msg;
            if (res.has_value()) {
                auto [shm_fd, info] = std::move(res.value());
                std::memcpy(resp.payload_, &info, sizeof(info));
                (void)client->sendSurely(
                    {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)}, false, shm_fd);
                ::close(shm_fd); // kernel duplicates the fd for the recipient
            } else {
                // Signal failure: zero dimensions
                shared::ScreencopyFrameInfo fail{};
                std::memcpy(resp.payload_, &fail, sizeof(fail));
                (void)client->sendSurely(
                    {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            }
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Headless") == 0) {
        HeadlessService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Input") == 0) {
        // (1 and 2 hid the pointer everywhere, for any app that asked, till it said otherwise:
        // it's held for a window now, ShellOpcode::PointerHold.)
        if (msg->opcode_ == 0x03) {
            // Cursor shape change request (wp_cursor_shape_v1)
            uint32_t shape = 0;
            std::memcpy(&shape, msg->payload_, sizeof(shape));
            if (shape > 35) {              // a picture of its own (cursor_picture.h), or no shape at all
                cursorpicture::Picture picture;
                struct stat st{};
                int32_t hot[2];
                std::memcpy(hot, msg->payload_ + sizeof(shape), sizeof(hot));
                constexpr size_t kBytes = sizeof(picture.pixels);
                shape = 1;
                if (fd_opt.isValid() && ::fstat(fd_opt.get(), &st) == 0 && S_ISREG(st.st_mode) &&
                    ::pread(fd_opt.get(), picture.pixels.data(), kBytes, 0) == static_cast<ssize_t>(kBytes)) {
                    picture.hot_x = std::clamp(hot[0], 0, static_cast<int32_t>(cursorpicture::kSide) - 1);
                    picture.hot_y = std::clamp(hot[1], 0, static_cast<int32_t>(cursorpicture::kSide) - 1);
                    // (Kept only for the one that may show it: the window the pointer is over.)
                    if (const auto on = compositor::g_surface_clients.find(compositor::g_hover_surface); on != compositor::g_surface_clients.end() && on->second == client) shape = KeepCursorPicture(picture);
                }
            }
            if (cursor_shape_cb_) cursor_shape_cb_(client, shape);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Display") == 0) {
        // Sandboxed apps may query display state but may not change system-wide settings.
        const uint32_t op = msg->opcode_;
        const bool is_write_op =
            op == static_cast<uint32_t>(shared::DisplayOpcode::SetOutputScale) ||
            op == static_cast<uint32_t>(shared::DisplayOpcode::SetVrrEnabled);
        if (!client->isTrusted() && is_write_op && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Display write (opcode 0x"
                      << std::hex << op << std::dec << ")\n";
        } else {
            DisplayService::ProcessMessage(client, *msg, stack, drm);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MIME") == 0) {
        MimeService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.AppManager") == 0) {
        auto respond = [&](const auto& payload) {
            shared::XBusMessage resp = *msg;
            std::memcpy(resp.payload_, &payload, sizeof(payload));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        };
        auto respond_ok = [&]() {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        };

        // Settings > Apps: an app's data folder, in Files (the shell starts it there).
        if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerOpcode::OpenData)) {
            shared::AppIdentifierRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            const std::string id = wireString(req.identifier_);
            int32_t result = -ENOENT;
            if (fbx::shared::appdata::fits(id)) {
                const std::string dir = fbx::shared::appdata::dataDir(id);
                shared::XBusMessage to{};
                std::strncpy(to.service_name_, "com.freebsdx.Shell", sizeof(to.service_name_) - 1);
                to.opcode_ = static_cast<uint32_t>(shared::ShellOpcode::LaunchWithFile);
                shared::ShellLaunchRequest launch{};
                std::strncpy(launch.app_id_, "com.freebsdx.files", sizeof(launch.app_id_) - 1);
                if (dir.size() < sizeof(launch.file_path_)) {
                    std::memcpy(launch.file_path_, dir.data(), dir.size());
                    std::memcpy(to.payload_, &launch, sizeof(launch));
                    result = SendToShell(to) ? 0 : -ESRCH;
                } else result = -ENAMETOOLONG;
            }
            shared::AppDone done{};
            done.result_ = result;
            respond(done);
        } else
        if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerCatalogOpcode::UpdateCatalog)) {
            aside([]() {
                try {
                    auto st = AppManagerService::updateCatalog();
                    shared::XBusMessage bcast{};
                    std::strncpy(bcast.service_name_, "com.freebsdx.AppManager", sizeof(bcast.service_name_)-1);
                    bcast.opcode_ = static_cast<uint32_t>(shared::AppManagerCatalogOpcode::CatalogUpdated);
                    std::memcpy(bcast.payload_, &st, sizeof(st));
                    BroadcastXBusMessage(bcast);
                } catch (...) {
                    std::cerr << "[AppManager] updateCatalog threw\n";
                }
            });
            shared::AppManagerCatalogState updating{};
            updating.updating_ = 1;
            std::strncpy(updating.catalog_url_, "https://pkg.freebsd-x.org/catalog.json",
                         sizeof(updating.catalog_url_)-1);
            respond(updating);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerCatalogOpcode::ListRemote)) {
            shared::AppManagerPageRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            auto pg = AppManagerService::listRemote(req.page_);
            respond(pg);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerCatalogOpcode::SearchRemote)) {
            shared::AppManagerSearchRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            auto pg = AppManagerService::searchRemote(req);
            respond(pg);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerCatalogOpcode::InstallRemote)) {
            if (!client->isTrusted() && !peer::isOneOf(client->fd(), {"settings"})) { respond_ok(); }
            else {
                shared::AppManagerRemoteInstallRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                AppManagerService::installRemote(req, client);
                respond_ok();
            }
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerOpcode::ListAll))
            files_worker.post([m = *msg, client] { AppManagerService::ProcessMessage(client, m); });
        // (Checked, unpacked and copied: minutes, for a big one, and the whole desktop stood still.)
        else if (msg->opcode_ == static_cast<uint32_t>(shared::AppManagerOpcode::Install) ||
                 msg->opcode_ == static_cast<uint32_t>(shared::AppManagerOpcode::Inspect))
            aside([m = *msg, client] { AppManagerService::ProcessMessage(client, m); });
        else {
            AppManagerService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.PackageSigning") == 0) {
        // Sandboxed apps may not mutate the trust store or change policy.
        const bool is_mutating =
            msg->opcode_ == static_cast<uint32_t>(shared::PackageSigningOpcode::ImportKey) ||
            msg->opcode_ == static_cast<uint32_t>(shared::PackageSigningOpcode::RemoveKey) ||
            msg->opcode_ == static_cast<uint32_t>(shared::PackageSigningOpcode::SetPolicy);

        if (!client->isTrusted() && is_mutating && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: sandboxed app tried to mutate package trust store\n";
            // Send a failure response so the client doesn't hang
            shared::PkgSigningStatusResponse sr{};
            sr.success_ = 0;
            std::strncpy(sr.message_, "denied: sandboxed", sizeof(sr.message_) - 1);
            shared::XBusMessage deny = *msg;
            std::memset(deny.payload_, 0, sizeof(deny.payload_));
            std::memcpy(deny.payload_, &sr, sizeof(sr));
            (void)client->sendSurely(
                {reinterpret_cast<const uint8_t*>(&deny), sizeof(deny)});
        } else {
            PkgSigningService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Shell") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::LaunchWithFile)) {
            launchForApp(client, *msg, fd_opt.get());
        }
        // The shell asks for the keyboard while a popup that takes typing is open.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::KeyboardGrab) && client->isTrusted()) {
            uint32_t on = 0;
            std::memcpy(&on, msg->payload_, sizeof(on));
            shellKeyboardGrab(on != 0);
        }
        // The shell put all the windows away.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::AllWindows) && client->isTrusted()) {
            g_all_windows = false;
        }
        // A shell that starts, maybe after another crashed: what's there already.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::GetState) && client->isTrusted() && stack) {
            g_all_windows = false;   // (a new shell has nothing up)
            BroadcastWorkspaceChanged(stack->desk());
            RebuildAndBroadcastWindowList(stack);
        }
        // The shell answers: it still runs. (Only the shell's own answer counts.)
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::Alive) && client->isTrusted()) {
            uint32_t serial = 0;
            std::memcpy(&serial, msg->payload_, sizeof(serial));
            shellAnswered(client.get(), serial);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::Fullscreen)) {
            shared::FullscreenRequest r{};
            std::memcpy(&r, msg->payload_, sizeof(r));
            windowFullscreen(client.get(), r.surface_id_, r.on_ != 0);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::PointerHold)) {
            shared::FullscreenRequest r{};
            std::memcpy(&r, msg->payload_, sizeof(r));
            windowHoldsPointer(client.get(), r.surface_id_, r.on_ != 0);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::OpenHere) && client->isTrusted()) {
            shared::OpenHere o{};
            std::memcpy(&o, msg->payload_, sizeof(o));
            const uint32_t there = openHere(o, stack) ? 1 : 0;
            response = *msg;
            std::memset(response.payload_, 0, sizeof(response.payload_));
            std::memcpy(response.payload_, &there, sizeof(there));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::OpenStart) && client->isTrusted()) {
            if (g_open_start) g_open_start();
        }
        // A shell just started: it has no list yet, and no pictures up.
        else if (trusted && msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::WindowRows)) {
            if (stack) stack->setPictures({});
            RebuildAndBroadcastWindowList(stack, true);
        }
        // Where the taskbar's buttons are (minimizing goes there): the shell's to say.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::TaskbarSpots) && client->isTrusted()) {
            shared::TaskbarSpots s{};
            std::memcpy(&s, msg->payload_, sizeof(s));
            if (stack) {
                stack->clearTaskbarSpots();
                for (uint32_t i = 0; i < std::min<uint32_t>(s.count_, std::size(s.spots_)); ++i)
                    stack->setTaskbarSpot(s.spots_[i].surface_id_, {static_cast<float>(s.spots_[i].x_), static_cast<float>(s.spots_[i].y_)});
            }
        }
        // A window into a snap layout's zone (#38): the shell's tiles and snap assist.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::SnapPlace) && client->isTrusted()) {
            shared::SnapPlace p{};
            std::memcpy(&p, msg->payload_, sizeof(p));
            if (g_snap_placed) g_snap_placed(p);
            if (redraw_cb_) redraw_cb_();
        }
        // Where the desktop's popups are (#39), lifted over the windows: only from the
        // client whose surface the desktop is now (one that went, its lifts with it).
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::DesktopLift)) {
            const auto owner = compositor::g_surface_clients.find(shared::kDesktopSurfaceId);
            if (stack && owner != compositor::g_surface_clients.end() && owner->second == client) {
                shared::ShellInputRegion r{};
                std::memcpy(&r, msg->payload_, sizeof(r));
                std::vector<WindowStack::Lift> lifts;
                for (uint32_t i = 0; i < std::min<uint32_t>(r.count_, std::size(r.rects_)); ++i)
                    if (r.rects_[i].w_ > 0 && r.rects_[i].h_ > 0)
                        lifts.push_back({static_cast<float>(r.rects_[i].x_), static_cast<float>(r.rects_[i].y_),
                                         static_cast<float>(r.rects_[i].w_), static_cast<float>(r.rects_[i].h_)});
                stack->setLifts(std::move(lifts));
                if (redraw_cb_) redraw_cb_();
            }
        }
        // Only the shell itself may say where its popups are.
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ShellOpcode::SetInputRegion) &&
                 client->isTrusted()) {
            shared::ShellInputRegion r{};
            std::memcpy(&r, msg->payload_, sizeof(r));
            shellregion::set(r);
            std::string desc;
            for (uint32_t i = 0; i < std::min<uint32_t>(r.count_, std::size(r.rects_)); ++i)
                desc += " " + std::to_string(r.rects_[i].w_) + "x" + std::to_string(r.rects_[i].h_) + "@" +
                        std::to_string(r.rects_[i].x_) + "," + std::to_string(r.rects_[i].y_);
            std::cout << "[Shell] Input region:" << (desc.empty() ? " (none)" : desc) << "\n";
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Ping") == 0) {
        std::strncpy(reinterpret_cast<char*>(response.payload_), "PONG", 255);
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.DnD") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::DnDOpcode::Part)) {
            shared::DnDPart part{};
            std::memcpy(&part, msg->payload_, sizeof(part));
            if (g_dnd_parts_of.lock() != client) g_dnd_parts.clear();
            g_dnd_parts_of = client;
            shared::joinPart(g_dnd_parts, part);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::DnDOpcode::StartDrag)) {
            shared::DnDStartRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            g_dnd.active         = true;
            g_dnd.source_surface = req.surface_id_;
            g_dnd.source_client  = client;
            g_dnd.from_files     = peer::isOneOf(client->fd(), {"files"});
            g_dnd.current_target = UINT32_MAX;
            std::memcpy(g_dnd.mime_type, req.mime_type_, sizeof(g_dnd.mime_type));
            g_dnd.data.assign(req.data_, strnlen(req.data_, sizeof(req.data_)));
            if (g_dnd.data.empty() && g_dnd_parts_of.lock() == client) g_dnd.data = g_dnd_parts;
            g_dnd_parts.clear();
            std::cout << "[DnD] Drag started by surface " << req.surface_id_
                      << "  mime=" << req.mime_type_ << "\n";
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Sandbox") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::SandboxOpcode::EnterSandbox)) {
            // What the app says is only checked against the kernel: sandbox state
            // comes from it (IpcSocket::isSandboxed), never from this message.
            if (client->isSandboxed())
                std::cout << "[Sandbox] Client entered Capsicum capability mode.\n";
            else
                std::cerr << "[Sandbox] DENIED: " << (client->appId().empty() ? "a client" : client->appId())
                          << " says it entered the sandbox, but the kernel says it didn't\n";
            // Echo the message back as acknowledgement
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.SecurityContext") == 0) {
        SecurityContextService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Theme") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::ThemeOpcode::GetTheme)) {
            // Respond with current theme state — allowed even for sandboxed apps.
            shared::XBusMessage response = *msg;
            shared::ThemeState ts{};
            ts.dark_mode_  = g_dark_mode  ? 1u : 0u;
            ts.accent_idx_ = static_cast<uint32_t>(g_accent_idx);
            std::memcpy(response.payload_, &ts, sizeof(ts));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::ThemeOpcode::SetTheme)) {
            // System-wide theme changes are denied for sandboxed apps (but Settings, and the
            // Welcome's "Light or dark", #41).
            if (!client->isTrusted() && !peer::isOneOf(client->fd(), {"settings", "welcome"})) {
                std::cerr << "[XBusDispatcher] DENIED: an app attempted Theme write\n";
            } else {
                shared::ThemeSetRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                g_dark_mode  = (req.dark_mode_ != 0);
                g_accent_idx = (req.accent_idx_ <= 2u) ? static_cast<int>(req.accent_idx_) : 0;
                SaveTheme();
                BroadcastThemeChanged();
            }
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.IME") == 0) {
        ImeService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Accessibility") == 0) {
        AccessibilityService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.PowerProfile") == 0) {
        const bool is_write = (msg->opcode_ == static_cast<uint32_t>(shared::PowerProfileOpcode::SetProfile));
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted PowerProfile write\n";
        } else {
            PowerProfileService::ProcessMessage(client, *msg);
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Seat") == 0) {
        SeatService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.VirtualKeyboard") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::VirtualKeyboardOpcode::InjectKey)) {
            shared::VirtualKeyInput vk{};
            std::memcpy(&vk, msg->payload_, sizeof(vk));
            VirtualKeyboardService::queueKey(vk);
        }
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        return {true};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Camera") == 0) {
        // Runtime permission: a sandboxed app may use the camera only if the user
        // granted it (deny-by-default). Was previously a blanket deny for all
        // sandboxed apps; now it's a per-app grant via the AppSandbox panel.
        switch (gatePermission(client, *msg, PermissionStore::Camera, "camera")) {
            case Gate::Held: return {true};                  // replayed after the user's answer
            case Gate::Deny:
                (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
                return {true};
            case Gate::Allow: break;
        }
        camera_worker.post([m = *msg, client] {
            using O = shared::CameraOpcode;
            auto answer = [&](const auto& payload, int fd = -1) {
                shared::XBusMessage resp = m;
                std::memset(resp.payload_, 0, sizeof(resp.payload_));
                std::memcpy(resp.payload_, &payload, sizeof(payload));
                (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)}, false, fd);
            };
            auto take = [&](auto& req) { std::memcpy(&req, m.payload_, sizeof(req)); };
            UniqueFd fd;                     // (the kernel dups it for the app)
            switch (static_cast<O>(m.opcode_)) {
            case O::ListDevices:    { uint32_t page = 0; take(page); answer(CameraService::listDevices(page)); break; }
            case O::Open:           { shared::CameraOpenRequest r{}; take(r); answer(CameraService::openDevice(r)); break; }
            case O::Close:          answer(CameraService::closeDevice()); break;
            case O::Preview:        { const auto st = CameraService::startPreview(fd); answer(st, fd.get()); break; }
            case O::CaptureStill:   { shared::CameraStillRequest r{}; take(r); const auto res = CameraService::captureStill(r, fd); answer(res, fd.get()); break; }
            case O::StartRecording: { shared::CameraRecordRequest r{}; take(r); const auto st = CameraService::startRecording(r, fd); answer(st, fd.get()); break; }
            case O::StopRecording:  answer(CameraService::stopRecording()); break;
            default:                answer(uint32_t{0}); break;
            }
        });
        return {true};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Tray") == 0) {
        auto respond = [&](const auto& payload) {
            shared::XBusMessage resp = *msg;
            std::memcpy(resp.payload_, &payload, sizeof(payload));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        };
        auto respond_ok = [&]() {
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        };
        switch (static_cast<shared::TrayOpcode>(msg->opcode_)) {
            case shared::TrayOpcode::Register: {
                shared::TrayRegisterRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                auto entry = TrayService::registerIcon(req, client);
                return respond(entry), XBusResult{true};
            }
            case shared::TrayOpcode::Unregister: {
                shared::TrayIdRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                TrayService::unregister(req.id_);
                return respond_ok(), XBusResult{true};
            }
            case shared::TrayOpcode::SetIcon: {
                shared::TrayUpdateRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                TrayService::setIcon(req);
                return respond_ok(), XBusResult{true};
            }
            case shared::TrayOpcode::SetTooltip: {
                shared::TrayUpdateRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                TrayService::setTooltip(req);
                return respond_ok(), XBusResult{true};
            }
            case shared::TrayOpcode::SetStatus: {
                shared::TrayStatusRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                TrayService::setStatus(req);
                return respond_ok(), XBusResult{true};
            }
            case shared::TrayOpcode::ListEntries: {
                shared::TrayPageRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                auto pg = TrayService::listEntries(req.page_);
                return respond(pg), XBusResult{true};
            }
            case shared::TrayOpcode::Click: {
                shared::TrayIdRequest req{};
                std::memcpy(&req, msg->payload_, sizeof(req));
                TrayService::dispatchClick(req.id_);
                return respond_ok(), XBusResult{true};
            }
            default:
                return respond_ok(), XBusResult{true};
        }
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.FileChooser") == 0) {
        using O = shared::FileChooserOpcode;
        const auto op = static_cast<O>(msg->opcode_);
        if (op == O::OpenFile || op == O::OpenFiles || op == O::SaveFile ||
            op == O::OpenFd || op == O::SaveFd || op == O::OpenFds) {
            shared::FileChooserRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            FileChooserService::requestOpen(msg->opcode_, msg->transaction_id_, req, client);
        } else if (op == O::Respond) {
            shared::FileChooserResponse resp{};
            std::memcpy(&resp, msg->payload_, sizeof(resp));
            FileChooserService::handleRespond(resp);
            // ack to xshell — full envelope (ack = *msg already echoes the
            // transaction id); a payload-only 256B send would be dropped by the
            // client's 300B framing and never reach the Call callback.
            shared::XBusMessage ack = *msg;
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&ack), sizeof(ack)});
        } else if (op == O::NextFd) {
            shared::FileChooserResponse asked{};
            std::memcpy(&asked, msg->payload_, sizeof(asked));
            FileChooserService::handOver(asked.request_id_, msg->transaction_id_, client);
        }
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ClipboardHistory") == 0) {
        ClipboardHistoryService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.CrashReporter") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Security") == 0) {
        SecurityEventsService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.AppSandbox") == 0) {
        AppSandboxService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Locale") == 0) {
        LocaleService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Sessions") == 0) {
        SessionService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.NetConns") == 0) {
        onWorker(&NetConnService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MountedVolumes") == 0) {
        MountedVolService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Process") == 0) {
        ProcessService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.SysLog") == 0) {
        syslog_worker.post([m = *msg, client] { SysLogService::handleMessage(m, client); });
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Usb") == 0) {
        onWorker(&UsbService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.UsbDevice") == 0) {
        onWorker(&UsbDeviceService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Smart") == 0) {
        onWorker(&SmartService::handleMessage, *msg, client);   // (a drive that's asleep takes ten seconds to say how it is)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.KernelModules") == 0) {
        onWorker(&KmodService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.AppSettings") == 0) {
        // Each app's own (which one goes by its executable); who may reset all: appMayCall.
        AppSettingsService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MediaFolder") == 0) {
        MediaFolderService::handleMessage(*msg, client);   // (who may do what: appMayCall)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.OpenFiles") == 0) {
        OpenFilesService::handleMessage(*msg, client, std::move(fd_opt));   // (each app its own; the rest: the shell)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Sticks") == 0) {
        SticksService::handleMessage(*msg, client);        // (who may: appMayCall)
        return {true, std::nullopt};
    }
    else if (const ShellOnlyService* svc = shellOnlyService(msg->service_name_)) {
        // Root actions via the broker (Services/Jails/ZfsPools/BootEnv/NTP/
        // RemoteLogin), the user's crontab, SSH keys, captures, env and
        // autostart files, print jobs, input devices, network mounts, VMs,
        // containers, TOTP secrets, reminders, text replacements, the
        // auto-lock policy, quiet hours, notification sounds, screen captures,
        // app permissions, presentation mode, backups, game controllers, the
        // EQ, charging and the input method: shell panels only.
        // Apps get no reply, like the other trusted-only services.
        if (!trusted && !settings && !welcome)
            std::cerr << "[XBusDispatcher] DENIED: untrusted app attempted "
                      << msg->service_name_ << "\n";
        else if (svc->in_order)
            files_worker.post([fn = svc->fn, m = *msg, client] { fn(m, client); });
        else if (svc->slow)
            aside([fn = svc->fn, m = *msg, client] { fn(m, client); });
        else
            svc->fn(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.BatteryHealth") == 0) {
        files_worker.post([m = *msg, client] { BatteryHealthService::handleMessage(m, client); });
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Keymap") == 0) {
        KeymapService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.LocationServices") == 0 ||
             std::strcmp(msg->service_name_, "com.freebsdx.Location") == 0) {
        LocationService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.KeyboardBacklight") == 0) {
        KbdBacklightService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Energy") == 0) {
        onWorker(&EnergyService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ColorProfile") == 0) {
        ColorProfileService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.DnsConfig") == 0) {
        network_worker.post([m = *msg, client] { DnsConfigService::handleMessage(m, client); });   // (the root service writes it)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Firewall") == 0) {
        // Off the loop: pfctl and the root helper are asked, and it may be busy.
        aside([m = *msg, client] { FirewallService::handleMessage(m, client); });
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.LocalAi") == 0) {
        LocalAiService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.PkgUpdates") == 0) {
        packages_worker.post([m = *msg, client] { PkgUpdatesService::handleMessage(m, client); });
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.AirplaneMode") == 0) {
        bluetooth_worker.post([m = *msg, client] { AirplaneModeService::handleMessage(m, client); });
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.DoNotDisturb") == 0) {
        DoNotDisturbService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.NightLight") == 0) {
        NightLightService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ReduceMotion") == 0) {
        ReduceMotionService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.WakeLock") == 0) {
        WakeLockService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.GameMode") == 0) {
        GameModeService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MicMute") == 0) {
        MicMuteService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ScrollDir") == 0) {
        ScrollDirService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.GPS") == 0) {
        GpsService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Modem") == 0) {
        ModemService::ProcessMessage(client, *msg);   // (what takes long goes to a worker there)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Timezone") == 0) {
        TimezoneService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Thermal") == 0) {
        ThermalService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ScreenTimeout") == 0) {
        ScreenTimeoutService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Pointer") == 0) {
        PointerService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.ColorFilter") == 0) {
        ColorFilterService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Touchpad") == 0) {
        TouchpadService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.SystemSounds") == 0) {
        SystemSoundsService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Privacy") == 0) {
        PrivacyService::handleMessage(*msg, client);
        if (PrivacyService::cameraBlocked()) camera_worker.post([] { CameraService::blocked(); });
        if (PrivacyService::micBlocked()) mic::blocked();   // (recordings going end now)
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.FocusMode") == 0) {
        FocusModeService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.RefreshRate") == 0) {
        RefreshRateService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Screens") == 0) {
        ScreensService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Gesture") == 0) {
        GestureService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.A11ySettings") == 0) {
        A11ySettingsService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.A11yPanel") == 0) {
        A11ySettingsService::handlePanelMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Proxy") == 0) {
        ProxyService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.SavedWifi") == 0) {
        onWorker(&SavedWifiService::handleMessage, *msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.WakeOnLan") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Contacts") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Keychain") == 0) {
        KeychainService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Notes") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.WebData") == 0) {
        DataHelper::handleMessage(*msg, client, std::move(fd_opt));
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MediaPlayer") == 0) {
        MediaPlayerService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Weather") == 0) {
        WeatherService::handleMessage(*msg, client);
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Disk") == 0) {
        // Format and Eject are destructive — denied to sandboxed apps
        const bool is_destructive =
            msg->opcode_ == static_cast<uint32_t>(shared::DiskOpcode::Format) ||
            msg->opcode_ == static_cast<uint32_t>(shared::DiskOpcode::FormatDisk) ||
            msg->opcode_ == static_cast<uint32_t>(shared::DiskOpcode::Eject);
        const bool files_may = msg->opcode_ == static_cast<uint32_t>(shared::DiskOpcode::Format) && peer::isOneOf(client->fd(), {"files"});
        if (!client->isTrusted() && is_destructive && !files_may && !peer::isOneOf(client->fd(), {"diskmanager"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted Disk destructive op\n";
        } else {
            disk_worker.post([m = *msg, client] { DiskService::handleMessage(m, client); });
        }
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.FontManager") == 0) {
        // InstallFont and RemoveFont denied to sandboxed apps
        const bool is_write =
            msg->opcode_ == static_cast<uint32_t>(shared::FontManagerOpcode::InstallFont) ||
            msg->opcode_ == static_cast<uint32_t>(shared::FontManagerOpcode::RemoveFont);
        // The desktop's font: Settings' to choose (Appearance), no other app's.
        const bool sets_desktop = msg->opcode_ == static_cast<uint32_t>(shared::FontManagerOpcode::SetDesktopFont);
        if (!client->isTrusted() && is_write && !peer::isOneOf(client->fd(), {"fontmanager"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted FontManager write\n";
        } else if (!client->isTrusted() && sets_desktop && !peer::isOneOf(client->fd(), {"settings"})) {
            std::cerr << "[XBusDispatcher] DENIED: an app attempted to set the desktop's font\n";
        } else {
            FontManagerService::handleMessage(*msg, client);
        }
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Wallpaper") == 0) {
        if (msg->opcode_ == static_cast<uint32_t>(shared::WallpaperOpcode::SetWallpaper)) {
            shared::WallpaperSetRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            req.path_[sizeof(req.path_) - 1] = '\0';
            ConfigService::set("wallpaper", req.path_);
            ConfigService::set("wallpaper.fit", std::to_string(req.fit_mode_));
            // The compositor owns the desktop background (drawn below windows);
            // reload it live so the change is visible immediately.
            if (comp) comp->setWallpaper(req.path_, req.fit_mode_);
            if (redraw_cb_) redraw_cb_();  // mark scene dirty → recomposite
            // Broadcast to all clients so other listeners (e.g. lock screen) update.
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(msg), sizeof(*msg)});   // (who asked: its answer)
            shared::XBusMessage bcast = *msg;
            bcast.transaction_id_ = 0;                  // (the rest: news, not the answer to a question of theirs)
            BroadcastXBusMessage(bcast);
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::WallpaperOpcode::GetWallpaper)) {
            shared::XBusMessage resp = *msg;
            shared::WallpaperSetRequest cur{};
            std::string path = ConfigService::get("wallpaper", "");
            std::strncpy(cur.path_, path.c_str(), sizeof(cur.path_) - 1);
            cur.fit_mode_ = static_cast<uint32_t>(
                safeConfigU32(ConfigService::get("wallpaper.fit", "0")));
            std::memcpy(resp.payload_, &cur, sizeof(cur));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::WallpaperOpcode::SetWorkspaceWallpaper)) {
            shared::WallpaperWorkspaceRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            req.path_[sizeof(req.path_) - 1] = '\0';
            std::string ws_key = "wallpaper.ws." + std::to_string(req.workspace_idx_);
            ConfigService::set(ws_key, req.path_);
            ConfigService::set(ws_key + ".fit", std::to_string(req.fit_mode_));
            // Single active workspace: reload the compositor background live.
            if (comp) comp->setWallpaper(req.path_, req.fit_mode_);
            if (redraw_cb_) redraw_cb_();  // mark scene dirty → recomposite
            // Broadcast so other listeners can react if this is the active workspace
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(msg), sizeof(*msg)});   // (who asked: its answer)
            shared::XBusMessage bcast = *msg;
            bcast.transaction_id_ = 0;                  // (the rest: news, not the answer to a question of theirs)
            BroadcastXBusMessage(bcast);
        } else if (msg->opcode_ == static_cast<uint32_t>(shared::WallpaperOpcode::GetWorkspaceWallpaper)) {
            shared::WallpaperWorkspaceRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            std::string ws_key = "wallpaper.ws." + std::to_string(req.workspace_idx_);
            // Fall back to global wallpaper if no per-workspace override is set
            std::string path = ConfigService::get(ws_key, "");
            if (path.empty()) path = ConfigService::get("wallpaper", "");
            std::string fit_key = path.empty() ? "wallpaper.fit" : ws_key + ".fit";
            shared::WallpaperWorkspaceRequest resp_data{};
            resp_data.workspace_idx_ = req.workspace_idx_;
            resp_data.fit_mode_ = static_cast<uint32_t>(
                safeConfigU32(ConfigService::get(fit_key, "0")));
            std::strncpy(resp_data.path_, path.c_str(), sizeof(resp_data.path_) - 1);
            shared::XBusMessage resp = *msg;
            std::memcpy(resp.payload_, &resp_data, sizeof(resp_data));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        }
        return {true, std::nullopt};
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.MonoAudio") == 0) {
        MonoAudioService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.OptStorage") == 0) {
        OptStorageService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.LoginItems") == 0) {
        // Shell-only: it decides what runs at login.
        files_worker.post([m = *msg, client] { LoginItemsService::ProcessMessage(client, m); });   // (the shell's and Settings': xbus_policy.h)
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.DefaultApps") == 0) {
        // Shell-only: which app opens your files.
        DefaultAppsService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.KeyboardShortcuts") == 0) {
        // Shell-only: an app could otherwise switch off Lock Screen.
        KeyboardShortcutsService::ProcessMessage(client, *msg);
    }
    else if (std::strcmp(msg->service_name_, "com.freebsdx.Window") == 0) {
        // An app may retitle / raise only its own windows (the shell: any).
        uint32_t target = 0;
        std::memcpy(&target, msg->payload_, sizeof(target));
        if (!trusted && !clientOwnsSurface(client.get(), target)) {
            std::cerr << "[XBusDispatcher] DENIED: Window op " << msg->opcode_
                      << " on surface " << target << " the caller doesn't own\n";
            return {true, std::nullopt};
        }
        if (msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::SetTitle) && stack) {
            shared::WindowTitleRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            req.title_[sizeof(req.title_) - 1] = '\0';
            stack->setWindowTitle(req.surface_id_, req.title_);
            if (redraw_cb_) redraw_cb_();   // its title bar shows it
            std::cout << "[WM] Surface " << req.surface_id_ << " title: " << req.title_ << "\n";
            RebuildAndBroadcastWindowList(stack); // title changed — refresh taskbar
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::SetBadge) && stack) {
            shared::WindowBadgeRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            if (stack->setWindowBadge(req.surface_id_, std::min(req.count_, shared::kMostBadge))) RebuildAndBroadcastWindowList(stack);
        }
        else if (msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Raise) && stack) {
            uint32_t sid = 0;
            std::memcpy(&sid, msg->payload_, sizeof(sid));
            stack->raiseToFocus(sid);
            if (raise_cb_) raise_cb_(sid);
            RebuildAndBroadcastWindowList(stack);
            std::cout << "[WM] Raise surface " << sid << "\n";
        }
        // A snap group's picture in the taskbar (#38): all of it comes back.
        else if (trusted && stack && msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::RaiseGroup)) {
            stack->raiseGroup(target);
            if (raise_cb_) raise_cb_(target);
            RebuildAndBroadcastWindowList(stack);
        }
        else if (trusted && stack && msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Pictures)) {
            shared::WindowPictures req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            std::vector<WindowStack::Picture> all;
            if (req.more_) all = stack->pictures();
            for (uint32_t i = 0; i < std::min<uint32_t>(req.count_, std::size(req.pictures_)) && all.size() < 64; ++i) {
                const auto& p = req.pictures_[i];
                if (std::isfinite(p.x_) && std::isfinite(p.y_) && p.w_ > 0.0f && p.h_ > 0.0f && p.w_ < 10000.0f && p.h_ < 10000.0f)
                    all.push_back({p.surface_id_, p.x_, p.y_, p.w_, p.h_});
            }
            stack->setPictures(std::move(all));
            if (redraw_cb_) redraw_cb_();
        }
        else if (trusted && stack && msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Maximize)) {
            for (const Window* w : stack->openWindows())
                if (w->surface_id_ == target && !w->is_maximized_) { stack->maximizeWindow(target); break; }
            if (redraw_cb_) redraw_cb_();
        }
        else if (trusted && msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::SetWorkspace)) {
            shared::WinWorkspaceRequest req{};
            std::memcpy(&req, msg->payload_, sizeof(req));
            if (workspace_cb_) workspace_cb_(req.workspace_idx_, req.surface_id_);
        }
        else if (trusted && (msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Minimize) ||
                             msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Close))) {
            if (window_cb_) window_cb_(target, msg->opcode_ == static_cast<uint32_t>(shared::WindowOpcode::Close));
            RebuildAndBroadcastWindowList(stack);
        }
    }

    return {true, std::nullopt};
}

} // namespace fbx::xserver
