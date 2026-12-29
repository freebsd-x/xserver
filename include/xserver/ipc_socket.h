#pragma once

#include "xserver/unique_fd.h"
#include "xserver/xbus_message_pool.h"
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <atomic>
#include <deque>
#include <memory>
#include <expected>
#include <mutex>
#include <system_error>

namespace fbx::xserver {

class IpcSocket {
public:
    explicit IpcSocket(UniqueFd fd) noexcept;
    explicit IpcSocket(const std::string& path) noexcept;

    bool connect() noexcept;
    [[nodiscard]] int fd() const noexcept { return fd_.get(); }

    // Send a payload with an optional file descriptor.
    std::expected<void, std::error_code> sendMessage(std::span<const uint8_t> data, int fd_to_send = -1) const noexcept;

    // Keys, clicks, and what a window is told once (its size, that it's hidden or to close):
    // none may be lost. With no room for one now it waits here,
    // and goes in its turn, before anything else, as the peer reads (flushUnsent). `latest`: a
    // move to a place, which takes the place of one waiting just before it. False if it's
    // dropped after all: the peer's gone, or has read nothing for very long.
    // `fd_to_send` goes with it: a copy of it is kept meanwhile (for 256 messages at most).
    bool sendSurely(std::span<const uint8_t> data, bool latest = false, int fd_to_send = -1) const noexcept;

    // Receive into a pool slot — zero heap allocation on the hot path.
    // The returned PooledSlot releases back to the pool when it goes out of scope.
    // Distinguishes EAGAIN (non-fatal) from disconnect errors via error_code.
    [[nodiscard]] std::expected<XBusMessagePool::PooledSlot, std::error_code>
        receiveIntoSlot(XBusMessagePool& pool, UniqueFd& out_fd) const noexcept;

    // Legacy API — allocates a std::vector<uint8_t>. Kept for callers outside the
    // main dispatch loop (e.g., tests, SDK client library).
    std::expected<std::pair<std::vector<uint8_t>, UniqueFd>, std::error_code> receiveMessage() const noexcept;

    // The kernel may take only the first part of a message when the peer's buffer is
    // nearly full (FreeBSD's SEQPACKET, non-blocking): the rest is kept and goes first,
    // as soon as there's room, so the message arrives whole. Meanwhile others are refused
    // (EAGAIN), as when the buffer is full. flushUnsent(): sends what it can of that rest,
    // without waiting; true once none is left. hasUnsent(): whether some is.
    // (And what sendSurely has waiting.)
    bool flushUnsent() const noexcept;
    [[nodiscard]] bool hasUnsent() const noexcept { return parts_ && parts_->has_unsent.load(std::memory_order_relaxed); }

    void setTrusted(bool trusted) noexcept { is_trusted_ = trusted; }
    [[nodiscard]] bool isTrusted() const noexcept { return is_trusted_; }

    // A test runner's, on a desktop started for one (remote_test.h): it showed the secret.
    void setTester() noexcept { is_tester_ = true; }
    [[nodiscard]] bool isTester() const noexcept { return is_tester_; }

    // Set when the client sends SandboxOpcode::EnterSandbox after calling cap_enter().
    // Sandboxed clients may not alter system-wide settings (theme, display, VRR, etc.).
    // Is the peer sandboxed (Capsicum capability mode)? Asked of the kernel,
    // not taken from the app's EnterSandbox message (ipc_socket.cc).
    [[nodiscard]] bool isSandboxed() const noexcept;

    // Security context identity — set when client sends SecurityContextOpcode::SetContext.
    void setAppId(std::string_view app_id) noexcept { app_id_ = std::string(app_id); }
    void setSandboxEngine(std::string_view engine) noexcept { sandbox_engine_ = std::string(engine); }
    void setInstanceId(std::string_view id) noexcept { instance_id_ = std::string(id); }
    [[nodiscard]] const std::string& appId() const noexcept { return app_id_; }
    // The installed app the peer runs, once found out (AppSettingsService::appOf).
    void setSettingsApp(std::string id) noexcept { settings_app_ = std::move(id); }
    [[nodiscard]] const std::string& settingsApp() const noexcept { return settings_app_; }
    [[nodiscard]] const std::string& sandboxEngine() const noexcept { return sandbox_engine_; }
    [[nodiscard]] const std::string& instanceId() const noexcept { return instance_id_; }

private:
    UniqueFd fd_;
    bool flushLocked() const noexcept;
    std::expected<size_t, std::error_code> receiveWhole(uint8_t* buf, size_t cap, UniqueFd& out_fd) const noexcept;
    // (Behind a pointer, so that the socket can still be moved.)
    struct Parts {
        std::mutex send_mu;                    // (threads send on one socket: messages mustn't mix)
        std::vector<uint8_t> unsent;           // the rest of a message the kernel took part of
        struct Waiting { std::vector<uint8_t> data; bool latest; UniqueFd fd; };
        std::deque<Waiting> waiting;           // whole ones, after that rest (sendSurely)
        std::atomic<bool> has_unsent{false};   // (either)
        std::mutex recv_mu;
        std::vector<uint8_t> part;             // the first part of a message whose rest hasn't come
        UniqueFd part_fd;                      // (and the descriptor that came with it)
        bool peer_marks = false;               // the peer marks its messages' ends (MSG_EOR): one
                                               // without the mark is then a part (a peer that doesn't, a
                                               // datagram socket's, never marks one)
    };
    std::unique_ptr<Parts> parts_ = std::make_unique<Parts>();
    std::string socket_path_;
    bool is_trusted_{false};
    bool is_tester_{false};
    mutable bool is_sandboxed_{false};   // cached once true (it can't become false)
    std::string app_id_;
    std::string settings_app_;
    std::string sandbox_engine_;
    std::string instance_id_;
};

} // namespace fbx::xserver
