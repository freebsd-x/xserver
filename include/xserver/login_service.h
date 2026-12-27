#pragma once
#include <string_view>
#include "xserver/ipc_socket.h"
#include "shared/protocol.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

namespace fbx::xserver {

class XsessiondSession;  // xserver/xsessiond_session.h

class LoginService {
public:
    /// Called once from main.cc after compositor initialises.
    /// shell_spawner is called (once) after successful auth to launch xshell.
    static void setShellSpawner(std::function<void()> fn) noexcept;
    // The sign-in screen xsessiond started (--sign-in-only): a right password
    // hands over to xsessiond, which starts that person's desktop as them, and
    // then `fn` ends this compositor. (No shell is started here.)
    static void setHandOver(std::function<void()> fn) noexcept { hand_over_ = std::move(fn); }

    /// Spawn the greeter (xlogin).  Called instead of spawn_shell() at startup.
    static void spawnGreeter() noexcept;

    /// End the active desktop session: drop the xsessiond session (records the utmpx
    /// logout + closes the PAM session) so a fresh login can start. The caller is
    /// responsible for tearing down the desktop process group and re-spawning the
    /// greeter (see the logout path in main.cc).
    static void endSession() noexcept;

    /// True while the greeter process is alive and no session has started yet.
    static bool isGreeterActive() noexcept;

    /// In the sign-in screen's place, the first-start page: nobody uses this computer yet.
    static void decidePage() noexcept;      // (spawnGreeter does; a headless sign-in screen, which starts none, by itself)
    static bool askingWho() noexcept { return asking_who_; }

    /// The IpcSocket of the greeter (may be null if it has not registered yet).
    static std::shared_ptr<IpcSocket> greeterClient() noexcept;

    /// XBus message handler. Returns true if message was handled.
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

private:
    static void listUsers(std::shared_ptr<IpcSocket> client) noexcept;
    static bool pamAuthenticate(const char* user, const char* password) noexcept;
    static void startSession(const char* username) noexcept;

    static std::atomic<bool>            greeter_active_;
    static std::atomic<bool>            asking_who_;
    static std::mutex                   state_mutex_;
    static std::weak_ptr<IpcSocket>     greeter_client_;
    static pid_t                        greeter_pid_;
    static std::function<void()>        shell_spawner_;
    static std::function<void()>        hand_over_;
    // Best-effort xsessiond session, held for the desktop session's lifetime so
    // the daemon records the login (utmpx / PAM session). Null when the daemon
    // isn't available — login still proceeds. Closed on process exit.
    static std::unique_ptr<XsessiondSession> active_session_;
};

} // namespace fbx::xserver
