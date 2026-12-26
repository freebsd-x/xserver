#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// Per-user services: everything runs as the session user, no broker. Lists
// are parsed by user_parse.h / shared/user_env.h; every request gets a framed
// reply echoing transaction_id_ (mutations reply with an empty ack) and
// mutations broadcast the service's *Changed opcode. The dispatcher only
// routes these from the trusted shell connection.

// com.freebsdx.CronJobs — `crontab -l`. A disabled job is its line commented
// out; SetJobEnabled rewrites that line and reinstalls with crontab(1).
// RunNow detaches the command with daemon(8).
class CronJobsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.SshKeys — ~/.ssh/authorized_keys (+ known_hosts count).
// RemoveKey rewrites the file atomically, mode 0600.
class SshKeysService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.Accounts (#37) — Settings' Accounts page: the caller's account and the
// people who can sign in, changed through the root broker's account.* actions.
class AccountsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    // Headless (main, at start): then a test's made-up folders may stand in for /etc.
    static void init(bool headless) noexcept;
    // For resetting somebody's settings: is that their password, and the desktop started again.
    using IsPassword = bool (*)(const char* login, const char* password);
    static void onReset(IsPassword right, void (*restart)()) noexcept;
};

// com.freebsdx.Captures — ~/Pictures/Screenshots (screenshots) and
// ~/Videos/Captures (recordings), newest first. TakeScreenshot goes through
// the hook main() installs (ScreenshotService); DeleteCapture only takes plain
// names inside those folders.
class CapturesService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    static void setScreenshotHook(void (*take)()) noexcept;
    static void added() noexcept;        // there's a new one: whoever shows them is told
};

// com.freebsdx.ScreenCapture — the same folders as Captures, one file per page
// with its full path, size, PNG dimensions and mtime, newest first. Capture
// takes a full-screen shot through the Captures hook, now or after delay_secs_
// (poll() is called once a second); DeleteCapture only removes a regular file
// directly inside one of the two folders.
class ScreenCaptureService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
    static void poll() noexcept;
};

// com.freebsdx.EnvVars — the compositor's inherited environment (read-only)
// plus the user's overrides in ~/.config/freebsdx/environment (editable),
// which xshell applies to every app it launches.
class EnvVarsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.StartupItems — the user's XDG autostart entries
// (~/.config/autostart/*.desktop, parsed by shared/autostart.h), which xshell
// launches at login. SetEnabled rewrites Hidden=; RemoveItem deletes the file.
// System-wide entries aren't listed (xshell doesn't launch them).
class StartupItemsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.Downloads — the files in ~/Downloads, newest first (2 per
// page). Ones a browser is still writing (.part/.crdownload/…) are "active";
// the rest are done. Nothing on this desktop produces downloads itself, so
// this reflects what browsers and tools put there. ClearCompleted hides the
// finished ones from the list (a cut-off time, never deleting files); OpenFile
// is done by the shell (it launches the default app), so it's only logged.
class DownloadsService {
public:
    // Those that finished since it was last asked: their paths.
    static std::vector<std::string> finished() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.Transfer — the in-progress downloads above, one per page, with
// the speed measured from how fast each file grows between polls. Cancel is
// refused: the transfer belongs to another program.
class TransferService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
