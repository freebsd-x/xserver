#pragma once

// xsessiond's native seat: the VT-switch state machine (seatd's job, done by
// xsessiond itself). Pure logic, no system calls: everything that touches the
// console or a device goes through SeatOps, so the daemon plugs in the real
// FreeBSD ioctls and the unit test plugs in a recorder. Header-only so the
// daemon (which links nothing of the compositor) and the test share it.
//
// The seat has one owner: the compositor connection that sent TakeSeat. While
// it owns the seat, a VT switch goes:
//
//   away:  kernel asks to release (SIGUSR1)
//            → push SeatDisable to the owner, wait for its DisableAck
//              (or kAckTimeoutMs, so a hung compositor can't trap the user)
//            → drop DRM master, revoke input fds, let the switch happen
//   back:  kernel hands the VT back (SIGUSR2)
//            → acknowledge, give DRM master back, push SeatEnable
//
// When the owner's connection closes — a clean exit or a crash — the console
// is put back (text mode, normal keyboard, automatic switching). Unless it asked
// for the screen to be held for the compositor that follows (hold): then the VT
// stays ours, with no owner, until that one takes it or kHoldMs is up.
//
// Several desktops share the one VT (switching user, design §17 step 5). Only
// the owner is in front; the others are behind: sent there as for a switch
// away (SeatDisable, its ack, master dropped, input revoked) but with no VT
// switch, the VT held for whoever comes in front next. Brought back, one gets
// master and SeatEnable as on a switch back. An owner that ends while others
// are behind leaves the VT held too: the sign-in screen comes next.

#include "xserver/xsessiond_protocol.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <string_view>
#include <vector>

namespace fbx::xserver::xsessiond {

// The VT number (1-based) of a console tty name: "ttyv0" → 1, "ttyva" → 11
// (vt(4) names them in hex). 0 for anything else ("pts/3", "console", "").
inline int vtFromTtyName(std::string_view name) noexcept {
    if (name.starts_with("/dev/")) name.remove_prefix(5);
    if (!name.starts_with("ttyv") || name.size() < 5 || name.size() > 6) return 0;
    int n = 0;
    for (char c : name.substr(4)) {
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (d < 0) return 0;
        n = n * 16 + d;
    }
    return n + 1;
}

class SeatOps {
public:
    virtual ~SeatOps() = default;
    // Claim the VT the owner runs on (its controlling tty; the active VT if it
    // has none): process-controlled switching, graphics mode, raw keyboard.
    // false = couldn't (nothing was changed).
    virtual bool takeVt(int owner_fd) = 0;
    // Give the VT back: text mode, the saved keyboard mode, automatic switching.
    virtual void restoreVt() = 0;
    // Let a pending switch away go ahead (VT_RELDISP 1).
    virtual void allowRelease() = 0;
    // Acknowledge getting the VT back (VT_RELDISP VT_ACKACQ).
    virtual void ackAcquire() = 0;
    // Switch to VT n (1-based). 0 or a negative errno.
    virtual int activateVt(int n) = 0;
    // The owner's devices: drop DRM master and revoke input before a switch
    // away; take DRM master back after the switch back.
    virtual void quiesceDevices(int owner_fd) = 0;
    virtual void resumeDevices(int owner_fd) = 0;
    // Send a SeatDisable/SeatEnable push. false = it couldn't be sent.
    virtual bool push(int owner_fd, Reply which) = 0;
};

class SeatController {
public:
    enum class State { Idle, Active, Releasing, Inactive, Held };
    static constexpr int64_t kAckTimeoutMs = 2000;
    static constexpr int64_t kHoldMs = 10'000;   // to end, and the next to start

    explicit SeatController(SeatOps& ops) noexcept : ops_(ops) {}

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] int owner() const noexcept { return owner_; }
    [[nodiscard]] bool isBehind(int fd) const noexcept { return std::ranges::find(behind_, fd) != behind_.end(); }
    [[nodiscard]] const std::vector<int>& behind() const noexcept { return behind_; }
    // Nobody in front, the VT still ours: for the next one to take.
    [[nodiscard]] bool vacant() const noexcept { return owner_ < 0 && state_ == State::Held; }

    // TakeSeat from connection fd. 1 = taken, -EBUSY = someone else owns it,
    // -EIO = the VT couldn't be claimed. Taking it again as the owner is fine.
    // One behind takes it only by being brought back (bringFront).
    int32_t take(int fd) noexcept {
        if (owner_ == fd) return 1;
        if (owner_ >= 0 || isBehind(fd)) return -EBUSY;
        hold_ = false;
        if (state_ != State::Held && !ops_.takeVt(fd)) return -EIO;   // (held: it's ours already)
        owner_ = fd;
        state_ = State::Active;
        return 1;
    }

    // HoldScreen from connection fd: keep the VT for the next owner once this
    // one has gone. 1 or a negative errno.
    int32_t hold(int fd, int64_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (fd != owner_ || owner_ < 0) return -EPERM;
        if (state_ != State::Active) return -EAGAIN;
        hold_ = true;
        hold_until_ms_ = now_ms + kHoldMs;
        return 1;
    }
    // Will the screen be kept when fd's connection closes?
    [[nodiscard]] bool holding(int fd) const noexcept {
        return hold_ && fd == owner_ && state_ == State::Active;
    }

    // The kernel wants the VT (someone switched away).
    void onReleaseRequest(int64_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (state_ == State::Held) { ops_.allowRelease(); letGo(); return; }
        if (state_ != State::Active) return;
        if (ops_.push(owner_, Reply::SeatDisable)) {
            state_ = State::Releasing;
            deadline_ms_ = now_ms + kAckTimeoutMs;
        } else {
            finishRelease();          // nobody to wait for
        }
    }

    // The owner says it has stopped touching the GPU.
    void onDisableAck(int fd) noexcept {
        if (fd == owner_ && state_ == State::Releasing) finishRelease();
    }

    // Called every loop pass: a release whose ack never came goes ahead anyway.
    void onTick(int64_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (state_ == State::Releasing && now_ms >= deadline_ms_) finishRelease();
        if (hold_ && now_ms >= hold_until_ms_) {
            hold_ = false;                          // (it asked, and never ended)
            if (state_ == State::Held) letGo();     // nobody came
        }
    }

    // How long the event loop may sleep (ms), or -1 for no deadline.
    [[nodiscard]] int pollTimeoutMs(int64_t now_ms) const noexcept {
        if (state_ != State::Releasing && !hold_) return -1;
        int64_t left = (state_ == State::Releasing ? deadline_ms_ : hold_until_ms_) - now_ms;
        return left <= 0 ? 0 : static_cast<int>(left);
    }

    // The kernel gave the VT back.
    void onAcquire() noexcept {
        if (owner_ < 0) return;
        ops_.ackAcquire();
        if (state_ != State::Inactive) return;   // never let go of it: nothing to undo
        ops_.resumeDevices(owner_);
        state_ = State::Active;
        (void)ops_.push(owner_, Reply::SeatEnable);
    }

    // A connection closed. If it owned the seat, hand the console back. The
    // daemon closes the connection's devices first, so the display is the
    // console's again by the time the VT goes back to text mode.
    void onDisconnect(int fd) noexcept {
        if (const auto it = std::ranges::find(behind_, fd); it != behind_.end()) {
            behind_.erase(it);                   // (one behind ended: nothing on screen changes)
            if (behind_.empty() && state_ == State::Held && !hold_) letGo();
            return;
        }
        if (fd != owner_ || owner_ < 0) return;
        if (state_ == State::Releasing && to_behind_) {   // (it ended on its way behind)
            to_behind_ = false;
            vacate();
            return;
        }
        if (holding(fd)) { owner_ = -1; state_ = State::Held; return; }
        if (state_ == State::Releasing) ops_.allowRelease();   // don't strand the switch
        if (!behind_.empty() && state_ == State::Active) {     // others wait: the sign-in screen next
            vacate();
            return;
        }
        letGo();
    }

    // Switching user: the owner goes behind. SeatDisable, then (its ack, or
    // kAckTimeoutMs) its master dropped and input revoked, and the VT held for
    // whoever comes in front. 1, or a negative errno.
    int32_t sendBehind(int fd, int64_t now_ms) noexcept {
        now_ms_ = now_ms;
        if (fd != owner_ || owner_ < 0) return -EPERM;
        if (state_ != State::Active) return -EAGAIN;   // (switched away to a console)
        hold_ = false;
        to_behind_ = true;
        if (ops_.push(owner_, Reply::SeatDisable)) {
            state_ = State::Releasing;
            deadline_ms_ = now_ms + kAckTimeoutMs;
        } else {
            finishRelease();
        }
        return 1;
    }

    // One behind comes in front again: master back, SeatEnable. Only while
    // nobody is in front. 1, or a negative errno.
    int32_t bringFront(int fd, int64_t now_ms) noexcept {
        now_ms_ = now_ms;
        const auto it = std::ranges::find(behind_, fd);
        if (it == behind_.end()) return -ESRCH;
        if (owner_ >= 0) return -EBUSY;
        if (state_ != State::Held && !ops_.takeVt(fd)) return -EIO;   // (given back meanwhile)
        behind_.erase(it);
        owner_ = fd;
        hold_ = false;
        state_ = State::Active;
        ops_.resumeDevices(fd);
        (void)ops_.push(fd, Reply::SeatEnable);
        return 1;
    }

    // The daemon is stopping: hand the console back as if the owner had gone.
    void shutdown() noexcept {
        behind_.clear();
        hold_ = false;
        if (state_ == State::Held) letGo();
        else if (owner_ >= 0) onDisconnect(owner_);
    }

    // SwitchVt from connection fd. Only the owner may switch.
    int32_t switchTo(int fd, int n) noexcept {
        if (fd != owner_) return -EPERM;
        if (n < 1 || n > 64) return -EINVAL;
        return ops_.activateVt(n);
    }

    // May connection fd open seat devices now? Not while another connection
    // owns the seat, and not while the owner is switched away (its devices
    // would be revoked anyway). With no owner, the plain broker rules apply.
    [[nodiscard]] int32_t deviceAccess(int fd) const noexcept {
        if (isBehind(fd)) return -EAGAIN;
        if (owner_ < 0) return 0;
        if (fd != owner_) return -EBUSY;
        return state_ == State::Active ? 0 : -EAGAIN;
    }

private:
    // The console back, and nobody's seat.
    void letGo() noexcept {
        ops_.restoreVt();
        owner_ = -1;
        hold_ = false;
        state_ = State::Idle;
    }

    void finishRelease() noexcept {
        ops_.quiesceDevices(owner_);
        if (to_behind_) {                // no VT switch: the VT stays, for the next
            to_behind_ = false;
            behind_.push_back(owner_);
            vacate();
            return;
        }
        ops_.allowRelease();
        state_ = State::Inactive;
    }

    // Nobody in front, the VT kept for kHoldMs (the sign-in screen comes).
    void vacate() noexcept {
        owner_ = -1;
        state_ = State::Held;
        hold_ = true;
        hold_until_ms_ = now_ms_ + kHoldMs;
    }

    SeatOps& ops_;
    State    state_ = State::Idle;
    int      owner_ = -1;
    int64_t  deadline_ms_ = 0;
    bool     hold_ = false;           // asked for, or Held
    int64_t  hold_until_ms_ = 0;
    bool     to_behind_ = false;      // the release under way sends the owner behind
    std::vector<int> behind_;         // desktops behind (connections), oldest first
    int64_t  now_ms_ = 0;             // the last time we were told
};

} // namespace fbx::xserver::xsessiond
