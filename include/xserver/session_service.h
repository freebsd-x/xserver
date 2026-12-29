#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <atomic>
#include <cstdint>
#include <utility>
#include <memory>

namespace fbx::xserver {

// com.freebsdx.Sessions — enumerate active login sessions (utmpx) and end them.
//   ListSessions(page) → SessionPage
//   KillSession(id)    → ack; the local graphical seat triggers logout (tear
//                        down the desktop + return to the greeter); other
//                        sessions get a best-effort SIGHUP to their leader.
//   SessionChanged     → broadcast after a session ends, so panels re-poll.
class SessionService {
public:
    // logout is invoked when KillSession targets the local graphical seat.
    static void init(std::function<void()> logout) noexcept;
    static void signOut() noexcept { if (logout_cb_) logout_cb_(); }   // (the shell's Sign Out)
    // Switch user (design §17 step 5): lock, then this desktop goes behind.
    static void setSwitchUser(std::function<void()> fn) noexcept { switch_cb_ = std::move(fn); }
    static void switchUser() noexcept { if (switch_cb_) switch_cb_(); }
    // Whether this desktop can switch user, and how many others are signed in.
    using InfoDone = std::function<void(bool can_switch, uint32_t others)>;   // (called once, on any thread)
    static void setInfo(std::function<void(InfoDone)> fn) noexcept { info_cb_ = std::move(fn); }
    static void info(InfoDone done) noexcept { if (info_cb_) info_cb_(std::move(done)); else done(false, 0); }
    // Behind (switched away from, still running): silent, and its idle and
    // battery timers stopped; the desktop in front does those.
    static void setBehind(bool b) noexcept { behind_ = b; }
    [[nodiscard]] static bool behind() noexcept { return behind_; }
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;

private:
    static void listSessions(const shared::XBusMessage& msg, IpcSocket* client) noexcept;
    static void killSession(const shared::XBusMessage& msg, IpcSocket* client) noexcept;

    static std::function<void()> logout_cb_;
    static inline std::function<void()> switch_cb_;
    static inline std::function<void(InfoDone)> info_cb_;
    static inline std::atomic<bool> behind_{false};
};

}  // namespace fbx::xserver
