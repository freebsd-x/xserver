#pragma once

// xsessiond's desktop launcher: each person's desktop as their own account
// (docs/xsessiond-design.md §17). Pure logic, no system calls: starting and
// stopping processes goes through DesktopOps, so the daemon plugs in fork/exec
// and setusercontext and the unit test plugs in a recorder. Header-only, like
// xsessiond_seat.h, so the daemon and the test share it.
//
//   start        → the sign-in screen (as xgreeter)
//   sign-in      → the greeter asks for the person's desktop (LaunchSession)
//                  and ends; once it has, their desktop starts, as them
//   sign-out     → their desktop ends → the person's session closed → the
//                  sign-in screen again
//   switch user  → the desktop in front goes behind (ShowSignIn), still
//                  running; once the seat is free, the sign-in screen. Someone
//                  else signs in (a desktop of their own, up to the limit), or
//                  one with a desktop behind picks it again (SwitchTo): the
//                  sign-in screen ends and that desktop comes in front.
//
// One desktop a person. A sign-in screen or desktop that keeps ending soon
// after it starts (five times running, each within kQuickExitMs) isn't
// started again: the console is left to the text login, and the reason logged.

#include <algorithm>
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
    // Send `user`'s desktop (in front; its process `pid`) behind: the seat's
    // part. false: it couldn't.
    virtual bool toBehind(const std::string& user, pid_t pid) { (void)user; (void)pid; return false; }
};

class DesktopController {
public:
    static constexpr int64_t kQuickExitMs = 10'000;   // ended this soon: a quick exit
    static constexpr int kMaxQuickExits = 5;          // so many running: give up
    static constexpr int64_t kHandOverMs = 5'000;     // the greeter's time to end
    static constexpr int kDefaultDesktops = 3;        // at once (8 GB: design §17 step 5)

    // Greeter: the sign-in screen in front. HandingOver: it was told who's
    // next and is ending. Desktop: someone's desktop in front. WaitingForSeat:
    // the one in front is going behind; the sign-in screen once it has.
    enum class State { Off, Greeter, HandingOver, Desktop, WaitingForSeat, GaveUp };

    explicit DesktopController(DesktopOps& ops) noexcept : ops_(ops) {}

    State state() const noexcept { return state_; }
    // In front: the sign-in screen's process, or the desktop's; -1 for none.
    pid_t pid() const noexcept {
        if (state_ == State::Greeter || state_ == State::HandingOver) return greeter_;
        if (const Desk* d = find(front_)) return d->pid;
        return -1;
    }
    // Whose desktop is in front ("" for none).
    const std::string& user() const noexcept { return front_; }
    // Everyone signed in, oldest first.
    std::vector<std::string> users() const {
        std::vector<std::string> v;
        for (const auto& d : desks_) v.push_back(d.user);
        return v;
    }
    bool has(const std::string& user) const noexcept { return find(user) != nullptr; }
    bool full() const noexcept { return static_cast<int>(desks_.size()) >= max_; }
    // `user`'s desktop's process (its session's leader), or -1.
    pid_t pidOf(const std::string& user) const noexcept { const Desk* d = find(user); return d ? d->pid : -1; }
    // Every process of ours, to collect when it ends.
    std::vector<pid_t> pids() const {
        std::vector<pid_t> v;
        if (greeter_ > 0) v.push_back(greeter_);
        for (const auto& d : desks_) if (d.pid > 0) v.push_back(d.pid);
        return v;
    }
    void setMaxDesktops(int n) noexcept { max_ = n < 1 ? 1 : n; }

    // At start (xsessiond_desktop="YES").
    void start(int64_t now) {
        if (state_ != State::Off) return;
        greeter(now);
    }

    // At start, `user` signed in already (xsessiond_autologin; the daemon has
    // opened their session): their desktop first. Signing out, or a desktop
    // that can't start, brings the sign-in screen as always.
    void startSignedIn(const std::string& user, int64_t now) {
        if (state_ != State::Off) return;
        if (user.empty()) greeter(now);
        else desktop(user, now);
    }

    // The sign-in screen asks for `user`'s desktop (it has their password:
    // the daemon checked). Taken only from the sign-in screen, once; not for
    // someone who has one (SwitchTo), nor past the limit.
    bool launch(const std::string& user, int64_t now) {
        if (state_ != State::Greeter || user.empty() || has(user) || full()) return false;
        pending_ = user;
        resume_ = false;
        handOver(now);
        return true;
    }

    // The sign-in screen picks someone whose desktop is behind (it has their
    // password): it ends, and theirs comes in front.
    bool switchTo(const std::string& user, int64_t now) {
        if (state_ != State::Greeter || !has(user)) return false;
        pending_ = user;
        resume_ = true;
        handOver(now);
        return true;
    }

    // "Switch user" from the desktop in front (`user`'s): it goes behind, and
    // the sign-in screen comes once the seat is free (seatFree).
    bool showSignIn(const std::string& user, int64_t now) {
        (void)now;
        if (state_ != State::Desktop || front_due_ || user.empty() || user != front_) return false;
        if (!ops_.toBehind(user, pidOf(user))) return false;
        front_.clear();
        state_ = State::WaitingForSeat;
        return true;
    }
    // The seat has nobody in front now: the sign-in screen, if it's due.
    void seatFree(int64_t now) {
        if (state_ == State::WaitingForSeat) greeter(now);
    }

    // A desktop behind is to come in front (picked at the sign-in screen, which
    // has ended): whose, or "" — once the seat is free, the daemon brings it
    // and says how that went (frontDone).
    const std::string& frontDue() const noexcept { static const std::string none; return front_due_ ? front_ : none; }
    void frontDone(bool ok, int64_t now) {
        if (!front_due_) return;
        front_due_ = false;
        if (!ok) {                       // (it can't come: the sign-in screen instead)
            front_.clear();
            greeter(now);
        }
    }

    // A child ended. `failed`: not a clean exit (a signal, or a nonzero status).
    // False if it wasn't one of ours.
    bool exited(pid_t pid, bool failed, int64_t now) {
        if (pid <= 0) return false;
        if (pid == greeter_) {
            const bool quick = now - greeter_started_ < kQuickExitMs;
            ops_.endGroup(pid);                    // (anything it left running)
            greeter_ = -1;
            switch (state_) {
            case State::HandingOver: {             // its work done (not counted: a
                const std::string who = pending_;  // desktop that crashes at once,
                pending_.clear();                  // again and again, still is)
                if (!resume_) desktop(who, now);
                else if (has(who)) { front_ = who; front_due_ = true; state_ = State::Desktop; }
                else greeter(now);                 // (theirs ended meanwhile)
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
        const auto it = std::ranges::find_if(desks_, [pid](const Desk& d) { return d.pid == pid; });
        if (it == desks_.end()) return false;
        const Desk d = *it;
        desks_.erase(it);
        ops_.endGroup(pid);
        ops_.endDesktop(d.user);
        if (state_ == State::Desktop && d.user == front_) {   // signed out (or it crashed)
            front_.clear();
            front_due_ = false;
            if (!count(now - d.started < kQuickExitMs && failed, "the desktop of " + d.user)) return true;
            greeter(now);
        }
        return true;                                // (one behind: nothing changes on screen)
    }

    // The greeter that asked for a desktop and hasn't ended: end it. Due when?
    // (-1: nothing due.)
    int64_t due() const noexcept { return state_ == State::HandingOver && !nudged_ ? deadline_ : -1; }
    void tick(int64_t now) {
        if (state_ == State::HandingOver && !nudged_ && now >= deadline_ && greeter_ > 0) {
            nudged_ = true;
            ops_.endGroup(greeter_);
        }
    }

    // xsessiond stopping: end whichever runs (each desktop's session closed too).
    void stop() {
        if (greeter_ > 0) ops_.endGroup(greeter_);
        for (const auto& d : desks_) {
            if (d.pid > 0) ops_.endGroup(d.pid);
            ops_.endDesktop(d.user);
        }
        if (state_ == State::HandingOver && !resume_ && !pending_.empty()) ops_.endDesktop(pending_);
        desks_.clear();
        greeter_ = -1;
        front_.clear();
        pending_.clear();
        front_due_ = false;
        state_ = State::Off;
    }

private:
    struct Desk { std::string user; pid_t pid = -1; int64_t started = 0; };

    const Desk* find(const std::string& user) const noexcept {
        if (user.empty()) return nullptr;
        const auto it = std::ranges::find_if(desks_, [&](const Desk& d) { return d.user == user; });
        return it == desks_.end() ? nullptr : &*it;
    }
    void handOver(int64_t now) {
        state_ = State::HandingOver;
        deadline_ = now + kHandOverMs;
    }
    void greeter(int64_t now) {
        nudged_ = false;
        greeter_ = ops_.startGreeter();
        greeter_started_ = now;
        state_ = State::Greeter;
        if (greeter_ < 0) giveUp("the sign-in screen couldn't be started");
    }
    void desktop(const std::string& user, int64_t now) {
        const pid_t pid = ops_.startDesktop(user);
        if (pid < 0) {
            ops_.endDesktop(user);
            greeter(now);                      // (back to signing in)
            return;
        }
        desks_.push_back({user, pid, now});
        front_ = user;
        state_ = State::Desktop;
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
        greeter_ = -1;
        ops_.gaveUp(why);
    }

    DesktopOps& ops_;
    State state_ = State::Off;
    pid_t greeter_ = -1;
    int64_t greeter_started_ = 0;
    std::vector<Desk> desks_;
    std::string front_;                 // in front (State::Desktop)
    bool front_due_ = false;            // front_ is still to be brought there
    std::string pending_;               // the sign-in screen's choice (HandingOver)
    bool resume_ = false;               // ... someone with a desktop behind
    int max_ = kDefaultDesktops;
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
