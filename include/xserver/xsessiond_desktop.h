#pragma once

// xsessiond's desktop launcher: each person's desktop as their own account
// (docs/xsessiond-design.md §17). Pure logic, no system calls: starting and
// stopping processes goes through DesktopOps, so the daemon plugs in fork/exec
// and setusercontext and the unit test plugs in a recorder. Header-only, like
// xsessiond_seat.h, so the daemon and the test share it.
//
//   start      → the sign-in screen (as xgreeter)
//   sign-in    → the greeter asks for the person's desktop (LaunchSession) and
//                ends; once it has, their desktop starts, as them
//   sign-out   → their desktop ends → the person's session closed → the
//                sign-in screen again
//
// A sign-in screen or desktop that keeps ending soon after it starts (five
// times running, each within kQuickExitMs) isn't started again: the console is
// left to the text login, and the reason logged.

#include <cstdint>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace fbx::xserver::xsessiond {

class DesktopOps {
public:
    virtual ~DesktopOps() = default;
    // Start the sign-in screen. Its process (the session leader), or -1.
    virtual pid_t startGreeter() = 0;
    // Start `user`'s desktop as them (the PAM session is already open). Its
    // process, or -1.
    virtual pid_t startDesktop(const std::string& user) = 0;
    // `user`'s desktop ended: close their PAM session and utmpx record.
    virtual void endDesktop(const std::string& user) = 0;
    // End what is left of the process group led by `pid`.
    virtual void endGroup(pid_t pid) = 0;
    // Given up (it kept ending): say why.
    virtual void gaveUp(const std::string& why) = 0;
};

class DesktopController {
public:
    static constexpr int64_t kQuickExitMs = 10'000;   // ended this soon: a quick exit
    static constexpr int kMaxQuickExits = 5;          // so many running: give up
    static constexpr int64_t kHandOverMs = 5'000;     // the greeter's time to end

    enum class State { Off, Greeter, HandingOver, Desktop, GaveUp };

    explicit DesktopController(DesktopOps& ops) noexcept : ops_(ops) {}

    State state() const noexcept { return state_; }
    pid_t pid() const noexcept { return pid_; }
    const std::string& user() const noexcept { return user_; }

    // At start (xsessiond_desktop="YES").
    void start(int64_t now) {
        if (state_ != State::Off) return;
        greeter(now);
    }

    // The sign-in screen asks for `user`'s desktop (it has their password:
    // the daemon checked). Taken only from the sign-in screen, once.
    bool launch(const std::string& user, int64_t now) {
        if (state_ != State::Greeter || user.empty()) return false;
        user_ = user;
        state_ = State::HandingOver;
        deadline_ = now + kHandOverMs;
        return true;
    }

    // A child ended. `failed`: not a clean exit (a signal, or a nonzero status).
    // False if it wasn't one of ours.
    bool exited(pid_t pid, bool failed, int64_t now) {
        if (pid <= 0 || pid != pid_) return false;
        const bool quick = now - started_ < kQuickExitMs;
        ops_.endGroup(pid);                    // (anything it left running)
        pid_ = -1;
        switch (state_) {
        case State::HandingOver:               // the greeter, its work done (not
            desktop(now);                      // counted: a desktop that crashes at
            break;                             // once, again and again, still is)
        case State::Desktop: {                 // signed out (or it crashed)
            const std::string who = user_;
            user_.clear();
            ops_.endDesktop(who);
            if (!count(quick && failed, "the desktop of " + who)) return true;
            greeter(now);
            break;
        }
        case State::Greeter:                   // the sign-in screen ended by itself
            if (!count(quick, "the sign-in screen")) return true;
            greeter(now);
            break;
        default:
            break;
        }
        return true;
    }

    // The greeter that asked for a desktop and hasn't ended: end it. Due when?
    // (-1: nothing due.)
    int64_t due() const noexcept { return state_ == State::HandingOver && !nudged_ ? deadline_ : -1; }
    void tick(int64_t now) {
        if (state_ == State::HandingOver && !nudged_ && now >= deadline_ && pid_ > 0) {
            nudged_ = true;
            ops_.endGroup(pid_);
        }
    }

    // xsessiond stopping: end whichever runs (the desktop's session closed too).
    void stop() {
        if (pid_ > 0) ops_.endGroup(pid_);
        if (state_ == State::Desktop || state_ == State::HandingOver) ops_.endDesktop(user_);
        pid_ = -1;
        user_.clear();
        state_ = State::Off;
    }

private:
    void greeter(int64_t now) {
        nudged_ = false;
        pid_ = ops_.startGreeter();
        started_ = now;
        state_ = State::Greeter;
        if (pid_ < 0) giveUp("the sign-in screen couldn't be started");
    }
    void desktop(int64_t now) {
        pid_ = ops_.startDesktop(user_);
        started_ = now;
        state_ = State::Desktop;
        if (pid_ < 0) {
            const std::string who = user_;
            user_.clear();
            ops_.endDesktop(who);
            greeter(now);                      // (back to signing in)
        }
    }
    // One more ending: false (and given up) once there have been too many quick ones.
    bool count(bool quick, const std::string& what) {
        quick_exits_ = quick ? quick_exits_ + 1 : 0;
        if (quick_exits_ < kMaxQuickExits) return true;
        giveUp(what + " ended " + std::to_string(quick_exits_) + " times, each soon after it started");
        return false;
    }
    void giveUp(const std::string& why) {
        state_ = State::GaveUp;
        pid_ = -1;
        ops_.gaveUp(why);
    }

    DesktopOps& ops_;
    State state_ = State::Off;
    pid_t pid_ = -1;
    std::string user_;
    int64_t started_ = 0;
    int64_t deadline_ = 0;
    bool nudged_ = false;
    int quick_exits_ = 0;
};

// The environment a person's desktop starts with: nothing of the daemon's
// (root's), only theirs. setusercontext(3) adds PATH, the locale and
// login.conf's own after this; PAM's (pam_getenvlist) come in `pam`, and
// can't replace these.
inline std::vector<std::string> desktopEnvironment(std::string_view user, std::string_view home,
                                                   std::string_view shell, std::string_view runtime_dir,
                                                   const std::vector<std::string>& pam = {}) {
    std::vector<std::string> env{
        "USER=" + std::string(user),
        "LOGNAME=" + std::string(user),
        "HOME=" + std::string(home),
        "SHELL=" + std::string(shell.empty() ? "/usr/sbin/nologin" : shell),   // (none: none)
        "XDG_RUNTIME_DIR=" + std::string(runtime_dir),
        "XBUS_SOCKET=" + std::string(runtime_dir) + "/freebsdx.sock",
    };
    const size_t own = env.size();
    for (const auto& kv : pam) {
        const size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        bool taken = false;
        for (size_t i = 0; i < own && !taken; ++i) taken = env[i].compare(0, eq + 1, kv, 0, eq + 1) == 0;
        if (!taken) env.push_back(kv);
    }
    return env;
}

// Where a person's desktop keeps its socket: /var/run/xdg/<user> (made by
// xsessiond, the user's, 0700, if it isn't there; never removed). Empty for a
// name that couldn't be a folder's.
inline std::string runtimeDir(std::string_view root, std::string_view user) {
    if (user.empty() || user.size() > 32 || user == "." || user == "..") return {};
    for (char c : user)
        if (!(c == '-' || c == '_' || c == '.' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            return {};
    return std::string(root) + "/" + std::string(user);
}

} // namespace fbx::xserver::xsessiond
