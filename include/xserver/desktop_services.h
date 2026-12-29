#pragma once

#include "shared/protocol.h"
#include "xserver/audio_eq.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fbx::xserver {

// An installed .xapp bundle: the system's (setSystemAppsDir)
// and the user's own (setUserAppsDir).
struct InstalledApp {
    std::string id;     // manifest identifier
    std::string name;
    std::string exec;   // bundle dir + manifest "executable"
    std::string base;   // binary name the build produces (out/<base>[_app]), lowercased
    bool system = false;   // from the system's folder (root's to change), not the user's
    std::string hosts;     // not the system's: those its manifest asks to fetch from (fetch_policy::appHosts)
    bool user_servers = false;   // its manifest's "servers": "user": it connects where the user chose
};
// Sorted by name. A user's bundle can't take an identifier a system one has,
// nor one under kReservedIdPrefix: those are the system's apps'.
[[nodiscard]] std::vector<InstalledApp> installedApps() noexcept;
// Every bundle, those that can't be used too, with why (Settings > Apps): the
// same rules as installedApps(), which is those with no problem.
struct CheckedApp {
    InstalledApp app;
    std::string folder;    // the bundle's path
    std::string version;
    std::string problem;   // "" = it can be used; else said plainly
};
[[nodiscard]] std::vector<CheckedApp> checkedApps() noexcept;
// The person's apps folder, and the system's; the server says at its start where they are.
void setUserAppsDir(std::function<std::string()> dir) noexcept;
void setSystemAppsDir(std::string dir) noexcept;
[[nodiscard]] std::string userAppsDir() noexcept;
[[nodiscard]] std::string systemAppsDir() noexcept;
inline constexpr const char* kReservedIdPrefix = "com.freebsdx.";

// The installed app whose binary the peer on `fd` is running, by executable —
// never by the client's self-declared XAPP_ID: a system app's binary as built
// (out/<base>[_app]) or installed, or any bundle's own. "" if it isn't one of
// the installed apps.
[[nodiscard]] std::string verifiedAppId(int fd) noexcept;
// Finds that out for all the system's apps, off the event loop, as the desktop starts: the first
// window of each waited for it, and everything with it (0.7 s with the disk busy, 2026-12-29).
void learnAppNames() noexcept;
// What to call the program on `fd` in a list: the app's name (in English: the list translates
// it), or for one that isn't an app its file's. "" if it can't be told.
[[nodiscard]] std::string programName(int fd) noexcept;

// com.freebsdx.Backup — archive jobs from ~/.config/freebsdx/backups
// ("name<TAB>source<TAB>destination"; default: the home folder → ~/Backups).
// RunJob writes <dest>/<name>-YYYYmmdd-HHMMSS.tar.gz with bsdtar on a worker
// thread (excluding the destination when it's inside the source); status and
// last run persist in ConfigService "backup.<id>.*". Manual runs only.
class BackupService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.GameController — gamepads among the kernel's evdev devices
// (`sysctl kern.evdev.input`, readable without root), USB or Bluetooth.
// FreeBSD has no calibration step and pairing lives in the Bluetooth stack,
// so Calibrate/Forget are acknowledged and logged only.
class GameControllerService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.AppTimeLimit — daily limits on how long an app may be in the
// foreground. The compositor credits the focused app (its XAPP_ID) every tick
// (main's 10 s timer, not while locked); usage resets each local day. When an
// app passes its limit you get one notification for the day — the app isn't
// closed (that could lose unsaved work). Limits name an installed app by its
// display name; persisted in ConfigService "applimit.*".
class AppTimeLimitService {
public:
    using Notify = std::function<void(const std::string& title, const std::string& message)>;
    using CloseApp = std::function<void(const std::string& app_id)>;
    // notify: the "Time limit reached" notification; close_app: close every
    // window of an app (the shell's "Time's up" card, CloseApp).
    static void init(Notify notify, CloseApp close_app) noexcept;
    static void tick(const std::string& app_id, uint32_t seconds) noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.AudioEq — 5-band EQ (audio_eq.h) persisted in ConfigService
// "audioeq.*"; init() installs the hook (AudioService::setEq in main) and
// applies the saved settings.
class AudioEqService {
public:
    static void init(std::function<void(const eq::Gains&)> apply) noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
