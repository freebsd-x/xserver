#include "xserver/ipc_socket.h"
#include "shared/protocol.h"
#include "xserver/peer_identity.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <iostream>
#include <stddef.h>
#include <algorithm>
#include <fcntl.h>
#include <atomic>
#include <cstdlib>

namespace fbx::xserver {

// The transport is SOCK_SEQPACKET (see connect() / the compositor's master
// socket), so every recvmsg returns exactly one whole datagram — provided it
// fits the receive buffer. If a datagram is larger, SEQPACKET truncates it: the
// kernel discards the tail and sets MSG_TRUNC. The receive buffers below are
// sized to the largest message (XBusMessage for receiveIntoSlot; 4 KiB for the
// legacy receiveMessage). Enforce that invariant at compile time so growing a
// message struct past the buffer is a build error, not a silent runtime drop.
static_assert(sizeof(shared::InputMessage)  <= sizeof(shared::XBusMessage),
              "InputMessage must fit the SEQPACKET slot buffer (sizeof XBusMessage)");
static_assert(sizeof(shared::RenderMessage) <= sizeof(shared::XBusMessage),
              "RenderMessage must fit the SEQPACKET slot buffer (sizeof XBusMessage)");
static_assert(sizeof(shared::XBusMessage)   <= 4096,
              "XBusMessage must fit receiveMessage()'s 4 KiB buffer");

bool IpcSocket::isSandboxed() const noexcept {
    if (!is_sandboxed_ && peer::inCapabilityMode(fd())) is_sandboxed_ = true;
    return is_sandboxed_;
}

IpcSocket::IpcSocket(UniqueFd fd) noexcept : fd_(std::move(fd)) {}

IpcSocket::IpcSocket(const std::string& path) noexcept : socket_path_(path) {}

bool IpcSocket::connect() noexcept {
    // SOCK_SEQPACKET (not STREAM): preserve message boundaries. With SOCK_STREAM
    // the kernel coalesces back-to-back messages into a single recvmsg, and the
    // receiver — which treats each read as exactly one message — then discards the
    // tail and desyncs the byte stream (producing phantom all-zero reads and lost
    // frames/input). SEQPACKET makes each recvmsg return exactly one sent message
    // (with its SCM_RIGHTS fd), so no framing layer is needed — BUT ONLY IF the
    // sender delimits records with MSG_EOR (see sendMessage). On FreeBSD, sends
    // without MSG_EOR coalesce and SEQPACKET degrades to a byte stream. Max
    // message is sizeof(XBusMessage) == the slot buffer, so records never split;
    // an oversized one would truncate (MSG_TRUNC), guarded above at compile time.
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);   // (not the children's)
    if (s < 0) return false;

    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    
    std::string path = socket_path_;
    if (path.empty()) path = "/tmp/freebsd-x.sock";
    
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path);

    if (::connect(s, (struct sockaddr*)&addr, len) < 0) {
        int err = errno;
        if (err != ECONNREFUSED) { // Don't spam during silent retries if desired
             std::cerr << "[IpcSocket] connect() to " << path << " failed: " << std::strerror(err) << "\n";
        }
        ::close(s);
        return false;
    }
    fd_ = UniqueFd(s);
    return true;
}

// One message, as much of it as the kernel takes; and a descriptor with it (-1: none).
static ssize_t sendOne(int socket, std::span<const uint8_t> data, int fd_to_send, int flags) noexcept {
    struct msghdr msg{};
    struct iovec iov{const_cast<uint8_t*>(data.data()), data.size()};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u{};
    if (fd_to_send >= 0) {
        msg.msg_control = u.buf;
        msg.msg_controllen = sizeof(u.buf);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));
    }
    return ::sendmsg(socket, &msg, flags);
}

std::expected<void, std::error_code> IpcSocket::sendMessage(std::span<const uint8_t> data, int fd_to_send) const noexcept {
    if (!fd_.isValid()) {
        return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    }

    // (Nothing is sent as one byte.)
    static constexpr uint8_t kNothing = '*';
    if (data.empty()) data = {&kNothing, 1};

    std::lock_guard lock(parts_->send_mu);
    if (!flushLocked()) return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));

    // MSG_EOR marks the end of a record. On FreeBSD's AF_UNIX SOCK_SEQPACKET the
    // boundary is NOT implicit per sendmsg: without MSG_EOR the kernel treats
    // back-to-back sends as one continued record, so recvmsg coalesces them and
    // the transport silently degrades to a byte stream (the very coalescing this
    // socket type was chosen to avoid). With MSG_EOR each message is its own
    // record and recvmsg returns exactly one per call.
    const ssize_t sent = sendOne(fd_.get(), data, fd_to_send, MSG_EOR);

    if (sent < 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    // Only its first part: the rest goes before anything else, or the next message would
    // be joined to it. (A descriptor went with the first part.)
    if (static_cast<size_t>(sent) < data.size()) {
        parts_->unsent.assign(data.begin() + sent, data.end());
        parts_->has_unsent.store(true, std::memory_order_relaxed);
        (void)flushLocked();
    }

    return {};
}

bool IpcSocket::flushLocked() const noexcept {
    auto& p = *parts_;
    while (!p.unsent.empty() || !p.waiting.empty()) {
        const bool rest = !p.unsent.empty();
        const std::vector<uint8_t>& next = rest ? p.unsent : p.waiting.front().data;
        const ssize_t n = sendOne(fd_.get(), next, rest ? -1 : p.waiting.front().fd.get(), MSG_EOR | MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) return false;
            p.unsent.clear();   // (gone: what's sent next says so)
            p.waiting.clear();
            break;
        }
        if (rest) {
            p.unsent.erase(p.unsent.begin(), p.unsent.begin() + n);
        } else {
            p.unsent.assign(next.begin() + n, next.end());   // (all of it, as a rule: nothing's left)
            p.waiting.pop_front();
        }
    }
    p.has_unsent.store(false, std::memory_order_relaxed);
    return true;
}

bool IpcSocket::sendSurely(std::span<const uint8_t> data, bool latest, int fd_to_send) const noexcept {
    constexpr size_t kMost = 4096, kMostFds = 256;
    if (data.empty()) return false;
    const auto sent = sendMessage(data, fd_to_send);
    if (sent) return true;
    const int why = sent.error().value();
    if (why != EAGAIN && why != EWOULDBLOCK && why != ENOBUFS) return false;
    std::lock_guard lock(parts_->send_mu);
    auto& waiting = parts_->waiting;
    if (latest && !waiting.empty() && waiting.back().latest) {
        waiting.back().data.assign(data.begin(), data.end());
        return true;
    }
    if (waiting.size() >= kMost) return false;
    UniqueFd kept;
    if (fd_to_send >= 0) {
        if (std::ranges::count_if(waiting, [](const auto& w) { return w.fd.isValid(); }) >= static_cast<ptrdiff_t>(kMostFds)) return false;
        kept.reset(::fcntl(fd_to_send, F_DUPFD_CLOEXEC, 0));
        if (!kept.isValid()) return false;   // (none to be had)
    }
    waiting.push_back({{data.begin(), data.end()}, latest, std::move(kept)});
    parts_->has_unsent.store(true, std::memory_order_relaxed);
    return true;
}

bool IpcSocket::flushUnsent() const noexcept {
    if (!hasUnsent()) return true;
    std::lock_guard lock(parts_->send_mu);
    return flushLocked();
}

// One whole message into buf: a part read before the rest was sent (FreeBSD marks the last
// part with MSG_EOR, when the sender asks: ours do) is kept until the rest comes, meanwhile
// EAGAIN. Its length, or an
// error as recvmsg's.
std::expected<size_t, std::error_code> IpcSocket::receiveWhole(uint8_t* buf, size_t cap, UniqueFd& out_fd) const noexcept {
    std::lock_guard lock(parts_->recv_mu);
    size_t len = std::min(parts_->part.size(), cap);
    std::memcpy(buf, parts_->part.data(), len);
    for (;;) {
        char control[CMSG_SPACE(sizeof(int))];
        struct iovec iov{buf + len, cap - len};
        struct msghdr mhdr{};
        mhdr.msg_iov        = &iov;
        mhdr.msg_iovlen     = 1;
        mhdr.msg_control    = control;
        mhdr.msg_controllen = sizeof(control);
        const ssize_t n = recvmsg(fd_.get(), &mhdr, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        if (n == 0)
            return std::unexpected(std::make_error_code(std::errc::connection_aborted));
        // A truncated datagram means a message exceeded the buffer (guarded against at
        // compile time above, so this is defence-in-depth). Log rather than error: the
        // caller treats any non-EAGAIN error as a client disconnect, and dropping the
        // connection over one oversized frame would be worse.
        if (mhdr.msg_flags & MSG_TRUNC)
            std::cerr << "[IpcSocket] WARNING: datagram truncated to " << len + n
                      << " bytes (exceeds the buffer); tail discarded by kernel\n";
        if (mhdr.msg_flags & MSG_CTRUNC)
            std::cerr << "[IpcSocket] WARNING: ancillary data (SCM_RIGHTS fd) truncated on recvmsg\n";
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&mhdr);
        if (cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            int fd;
            std::memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
            parts_->part_fd = UniqueFd(fd);
        }
        len += static_cast<size_t>(n);
#ifdef __FreeBSD__
        if (mhdr.msg_flags & MSG_EOR) parts_->peer_marks = true;
        const bool last = !parts_->peer_marks || (mhdr.msg_flags & (MSG_EOR | MSG_TRUNC)) || len >= cap;
#else
        const bool last = true;   // (elsewhere a record is read whole)
#endif
        if (last) {
            parts_->part.clear();
            out_fd = std::move(parts_->part_fd);
            return len;
        }
        parts_->part.assign(buf, buf + len);   // the rest comes after
    }
}

std::expected<XBusMessagePool::PooledSlot, std::error_code>
IpcSocket::receiveIntoSlot(XBusMessagePool& pool, UniqueFd& out_fd) const noexcept {
    if (!fd_.isValid())
        return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    auto owned = pool.acquireOwned();  // never null (thread_local fallback)
    XBusMessagePool::Slot* slot = owned.get();
    slot->byte_count_ = 0;
    const auto n = receiveWhole(reinterpret_cast<uint8_t*>(slot->buf_), sizeof(slot->buf_), out_fd);
    if (!n) return std::unexpected(n.error());
    slot->byte_count_ = *n;
    return owned;
}

std::expected<std::pair<std::vector<uint8_t>, UniqueFd>, std::error_code> IpcSocket::receiveMessage() const noexcept {
    if (!fd_.isValid()) {
        return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));
    }
    uint8_t buf[4096];
    UniqueFd received_fd;
    const auto n = receiveWhole(buf, sizeof(buf), received_fd);
    if (!n) return std::unexpected(n.error());
    return std::make_pair(std::vector<uint8_t>(buf, buf + *n), std::move(received_fd));
}

} // namespace fbx::xserver
