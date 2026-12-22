#pragma once

#include "xserver/seat_manager.h"   // ISeatManager, SeatDevice

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace fbx::xserver {

// The compositor's seat: devices and VT switching from xsessiond, the root
// daemon (it does seatd's job; there is no seatd). It open()s the allowlisted
// DRM/evdev node and passes the fd back over SCM_RIGHTS, so the unprivileged
// compositor never opens a privileged node itself.
//
// After takeSeat() xsessiond owns our VT and tells us about switches with
// unsolicited SeatDisable/SeatEnable push datagrams on this connection.
// dispatch() (driven from the compositor's event loop via getFd()) drains those
// and invokes the handlers registered with setActivationHandlers(); on
// SeatDisable it also answers DisableAck so the daemon drops DRM master only
// after the compositor has quiesced the GPU. See docs/xsessiond-design.md §16.
class XsessiondDeviceManager : public ISeatManager {
public:
    using ActivationFn = std::function<void()>;

    // Connect to xsessiond and confirm it advertises the device capability.
    // Returns an error if the daemon is unreachable or lacks kCapDevice.
    static std::expected<std::unique_ptr<XsessiondDeviceManager>, std::error_code>
        create() noexcept;

    // Wrap an already-connected SEQPACKET fd without the Hello handshake. Takes
    // ownership of the fd. Used by tests (drive activation over a socketpair);
    // also handy if a caller has already connected + negotiated.
    static std::unique_ptr<XsessiondDeviceManager> adopt(int fd) noexcept;

    ~XsessiondDeviceManager() noexcept override;

    XsessiondDeviceManager(const XsessiondDeviceManager&) = delete;
    XsessiondDeviceManager& operator=(const XsessiondDeviceManager&) = delete;

    std::expected<SeatDevice, std::error_code>
        openDevice(const std::string& path) noexcept override;
    std::expected<void, std::error_code>
        closeDevice(int device_id) noexcept override;
    [[nodiscard]] int getFd() const noexcept override;
    // Teardown: closeDevice() just closes our fd, no round trip, so exit can't
    // block on the daemon. Closing the connection ends every lease anyway.
    void beginShutdown() noexcept override { shutting_down_ = true; }
    // Drain any pending seat-activation push events and dispatch them to the
    // handlers below. Non-blocking when called on a readable fd (the event-loop
    // path). Returns an error only if the daemon connection is lost.
    std::expected<void, std::error_code> dispatch(int timeout_ms = 0) noexcept override;

    // Register the compositor's VT-switch reactions. on_disable must quiesce the
    // GPU (stop page-flipping) before it returns — dispatch() sends DisableAck
    // immediately afterward. on_enable reacquires + repaints. Either may be null.
    void setActivationHandlers(ActivationFn on_disable, ActivationFn on_enable) noexcept {
        on_disable_ = std::move(on_disable);
        on_enable_  = std::move(on_enable);
    }

    // Native seat: ask xsessiond to own this VT (switching, graphics mode, raw
    // keyboard, console restored when we go). true = it does — the caller must
    // then not grab the console keyboard itself. false = it doesn't here (an
    // older daemon, or another owner); nothing changed.
    bool takeSeat() noexcept;
    // The daemon refused us outright (EPERM: this program isn't one of the compositors
    // it serves, xsessiond_compositor in rc.conf); known after takeSeat().
    [[nodiscard]] bool refusedUs() const noexcept { return refused_; }
    // Switch to VT n (1-based), for Ctrl+Alt+Fn. Only after takeSeat().
    std::expected<void, std::error_code> switchVt(int n) noexcept;

    // About to end with another compositor to follow: xsessiond keeps the VT and
    // our last frame on screen for it. `console`: what the text console had there
    // (formatConsoleScreens). true: leave the display alone. false: put the
    // console back. Waits a second at most.
    bool holdScreen(const std::string& console) noexcept;

    // Switching user: this desktop (in front, locked) goes behind and the
    // sign-in screen comes. 1, or a negative errno (-EPERM not in front, …).
    int32_t showSignIn() noexcept;
    // How many other people have a desktop open (to warn before shutting down),
    // or a negative errno (-ENOSYS: one desktop at a time here).
    int32_t othersSignedIn() noexcept;
    // Called when this desktop comes back in front because its owner signed in
    // again at the sign-in screen (after the SeatEnable): it may unlock.
    void setOnFront(ActivationFn on_front) noexcept { on_front_ = std::move(on_front); }

    // Whether a SeatDisable/SeatEnable read while waiting for a reply is still
    // to be handled (dispatch() handles it). The event loop polls this, since
    // the socket won't read as ready for an event already taken off it.
    [[nodiscard]] bool hasPendingActivation() const noexcept { return !pending_.empty(); }

private:
    explicit XsessiondDeviceManager(int fd) noexcept : fd_(fd) {}
    void handleActivation(uint16_t reply) noexcept;
    int          fd_;
    ActivationFn on_disable_;
    ActivationFn on_enable_;
    ActivationFn on_front_;
    // Activation pushes that arrived ahead of a synchronous reply, in order.
    bool refused_ = false;
    std::vector<uint16_t> pending_;
    // Our copy of each leased fd (device id → fd), closed by closeDevice() as
    // the ISeatManager contract says — callers release their UniqueFd first.
    std::map<int, int> fds_;
    bool shutting_down_ = false;
};

} // namespace fbx::xserver
