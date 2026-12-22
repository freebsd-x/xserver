// Client side of xsessiond's seat: device brokering (OpenDevice/CloseDevice,
// fds over SCM_RIGHTS) and VT switching (TakeSeat/SwitchVt, SeatDisable/
// SeatEnable pushes) behind the ISeatManager interface. See
// docs/xsessiond-design.md §4a, §16 and xserver/xsessiond_protocol.h.

#include "xserver/xsessiond_device.h"
#include "xserver/xsessiond_protocol.h"

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace fbx::xserver {

using namespace fbx::xserver::xsessiond;

namespace {

std::string device_socket_path() {
    if (const char* env = ::getenv(kSocketPathEnv); env && env[0]) return env;
    return kDefaultSocketPath;
}

int device_connect() noexcept {
    const std::string path = device_socket_path();
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) return -1;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);   // (not the children's)
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Send a request datagram (header + one variable field).
bool send_request(int fd, Opcode op, uint32_t serial, const std::string& f1) noexcept {
    RequestHeader hdr{};
    hdr.magic      = kMagic;
    hdr.version    = kVersion;
    hdr.opcode     = static_cast<uint16_t>(op);
    hdr.serial     = serial;
    hdr.field1_len = static_cast<uint32_t>(f1.size());
    hdr.field2_len = 0;

    std::string msg;
    msg.reserve(sizeof(hdr) + f1.size());
    msg.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    msg.append(f1);
    // MSG_EOR delimits the SEQPACKET record; without it FreeBSD coalesces
    // back-to-back sends into one recvmsg (see IpcSocket::sendMessage).
    return ::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL | MSG_EOR)
           == static_cast<ssize_t>(msg.size());
}

// A seat-activation push (SeatDisable/SeatEnable): unsolicited, so it can
// arrive while a request waits for its reply. Those are set aside in order.
bool is_push(const ReplyHeader& rep) noexcept {
    return rep.serial == kPushSerial &&
           (rep.reply == static_cast<uint16_t>(Reply::SeatDisable) ||
            rep.reply == static_cast<uint16_t>(Reply::SeatEnable) ||
            rep.reply == static_cast<uint16_t>(Reply::SeatFront));
}

// Receive a plain reply datagram (no ancillary fd). Returns result or a
// negative sentinel on protocol error. Pushes read meanwhile go to pending.
constexpr int32_t kReplyError = -1000;
int32_t recv_reply(int fd, Reply expect, std::vector<uint16_t>& pending) noexcept {
    for (;;) {
        ReplyHeader rep{};
        ssize_t r = ::recv(fd, &rep, sizeof(rep), 0);
        if (r < 0 && errno == EINTR) continue;
        if (r != static_cast<ssize_t>(sizeof(rep))) return kReplyError;
        if (rep.magic != kMagic || rep.version != kVersion) return kReplyError;
        if (is_push(rep)) { pending.push_back(rep.reply); continue; }
        // An older daemon answers an opcode it doesn't know with Error.
        if (rep.reply == static_cast<uint16_t>(Reply::Error)) return rep.result;
        if (rep.reply != static_cast<uint16_t>(expect)) return kReplyError;
        return rep.result;
    }
}

// Receive a Device reply, extracting the SCM_RIGHTS fd when result >= 0.
// Returns the device id (>=0, *passed_fd set) or a negative errno (no fd).
int32_t recv_device(int fd, int& passed_fd, std::vector<uint16_t>& pending) noexcept {
    passed_fd = -1;
    ReplyHeader rep{};
    struct iovec io{ &rep, sizeof(rep) };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u{};
    struct msghdr m{};
    ssize_t r;
    for (;;) {
        m = msghdr{};
        m.msg_iov = &io;
        m.msg_iovlen = 1;
        m.msg_control = u.buf;
        m.msg_controllen = sizeof(u.buf);
        r = ::recvmsg(fd, &m, MSG_CMSG_CLOEXEC);
        if (r < 0 && errno == EINTR) continue;
        if (r == static_cast<ssize_t>(sizeof(rep)) && rep.magic == kMagic &&
            rep.version == kVersion && is_push(rep)) {
            pending.push_back(rep.reply);
            continue;
        }
        break;
    }
    if (r != static_cast<ssize_t>(sizeof(rep))) return -EIO;
    if (rep.magic != kMagic || rep.version != kVersion ||
        rep.reply != static_cast<uint16_t>(Reply::Device)) {
        return -EPROTO;
    }
    if (rep.result >= 0) {
        struct cmsghdr* c = CMSG_FIRSTHDR(&m);
        if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len == CMSG_LEN(sizeof(int))) {
            std::memcpy(&passed_fd, CMSG_DATA(c), sizeof(int));
        } else {
            return -EPROTO;   // daemon promised an fd but sent none
        }
    }
    return rep.result;
}

} // namespace

std::expected<std::unique_ptr<XsessiondDeviceManager>, std::error_code>
XsessiondDeviceManager::create() noexcept {
    int fd = device_connect();
    if (fd < 0) {
        return std::unexpected(std::make_error_code(std::errc::connection_refused));
    }
    // Confirm the daemon actually brokers devices before we commit to it.
    if (!send_request(fd, Opcode::Hello, 1, {})) {
        ::close(fd);
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    std::vector<uint16_t> none;   // no seat yet, so no pushes
    int32_t caps = recv_reply(fd, Reply::Welcome, none);
    if (caps < 0 || !(caps & kCapDevice)) {   // (an Error reply is negative)
        ::close(fd);
        return std::unexpected(std::make_error_code(std::errc::not_supported));
    }
    return std::unique_ptr<XsessiondDeviceManager>(new XsessiondDeviceManager(fd));
}

std::unique_ptr<XsessiondDeviceManager> XsessiondDeviceManager::adopt(int fd) noexcept {
    return std::unique_ptr<XsessiondDeviceManager>(new XsessiondDeviceManager(fd));
}

XsessiondDeviceManager::~XsessiondDeviceManager() noexcept {
    // Closing the connection tells the daemon to release every leased device.
    if (fd_ >= 0) ::close(fd_);
}

std::expected<SeatDevice, std::error_code>
XsessiondDeviceManager::openDevice(const std::string& path) noexcept {
    if (path.empty() || path.size() > kMaxField) {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }
    if (!send_request(fd_, Opcode::OpenDevice, 2, path)) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    int devfd = -1;
    int32_t res = recv_device(fd_, devfd, pending_);
    if (res < 0) {
        return std::unexpected(std::error_code(-res, std::generic_category()));
    }
    fds_[res] = devfd;
    return SeatDevice{ .fd_ = UniqueFd(devfd), .device_id_ = res };
}

std::expected<void, std::error_code>
XsessiondDeviceManager::closeDevice(int device_id) noexcept {
    if (shutting_down_) {
        if (auto it = fds_.find(device_id); it != fds_.end()) { ::close(it->second); fds_.erase(it); }
        return {};
    }
    uint32_t v = static_cast<uint32_t>(device_id);
    std::string id_field(reinterpret_cast<const char*>(&v), sizeof(v));
    if (!send_request(fd_, Opcode::CloseDevice, 3, id_field)) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    int32_t res = recv_reply(fd_, Reply::DeviceClosed, pending_);
    if (res != 0 && res != 1) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    // Ours is closed either way: 0 means the daemon had already ended the
    // lease (input revoked on a VT switch away), which is fine.
    if (auto it = fds_.find(device_id); it != fds_.end()) {
        ::close(it->second);
        fds_.erase(it);
    } else if (res == 0) {
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    }
    return {};
}

int XsessiondDeviceManager::getFd() const noexcept {
    return fd_;
}

bool XsessiondDeviceManager::takeSeat() noexcept {
    if (!send_request(fd_, Opcode::TakeSeat, 4, {})) return false;
    const int32_t res = recv_reply(fd_, Reply::SeatResult, pending_);
    refused_ = res == -EPERM;
    return res == 1;
}

std::expected<void, std::error_code> XsessiondDeviceManager::switchVt(int n) noexcept {
    uint32_t v = static_cast<uint32_t>(n);
    std::string f(reinterpret_cast<const char*>(&v), sizeof(v));
    if (!send_request(fd_, Opcode::SwitchVt, 5, f))
        return std::unexpected(std::make_error_code(std::errc::io_error));
    int32_t res = recv_reply(fd_, Reply::SeatResult, pending_);
    if (res == kReplyError) return std::unexpected(std::make_error_code(std::errc::io_error));
    if (res < 0) return std::unexpected(std::error_code(-res, std::generic_category()));
    return {};
}

bool XsessiondDeviceManager::holdScreen(const std::string& console) noexcept {
    if (console.size() > kMaxField) return false;
    const struct timeval most{1, 0};           // (we're ending: a stuck daemon mustn't stop us)
    (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof(most));
    return send_request(fd_, Opcode::HoldScreen, 6, console) &&
           recv_reply(fd_, Reply::SeatResult, pending_) == 1;
}

int32_t XsessiondDeviceManager::showSignIn() noexcept {
    if (!send_request(fd_, Opcode::ShowSignIn, 7, {})) return -EIO;
    const int32_t r = recv_reply(fd_, Reply::SeatResult, pending_);
    return r == kReplyError ? -EIO : r;
}

int32_t XsessiondDeviceManager::othersSignedIn() noexcept {
    if (!send_request(fd_, Opcode::Others, 8, {})) return -EIO;
    const int32_t r = recv_reply(fd_, Reply::SeatResult, pending_);
    return r == kReplyError ? -EIO : r;
}

void XsessiondDeviceManager::handleActivation(uint16_t reply) noexcept {
    switch (static_cast<Reply>(reply)) {
    case Reply::SeatDisable:
        // Quiesce the GPU first, *then* tell the daemon it may take DRM
        // master away. Order is the whole point (design §6).
        if (on_disable_) on_disable_();
        send_request(fd_, Opcode::DisableAck, kPushSerial, {});
        break;
    case Reply::SeatEnable:
        if (on_enable_) on_enable_();
        break;
    case Reply::SeatFront:
        if (on_front_) on_front_();
        break;
    default:
        break;   // ignore stray synchronous replies
    }
}

std::expected<void, std::error_code>
XsessiondDeviceManager::dispatch(int /*timeout_ms*/) noexcept {
    // Drain every pending datagram without blocking. This is called from the
    // compositor's event loop when fd_ is readable, so the interesting traffic
    // here is the daemon's unsolicited SeatDisable/SeatEnable push events
    // (serial == kPushSerial). Synchronous request replies (Device/DeviceClosed)
    // are consumed inline by openDevice()/closeDevice() and shouldn't surface
    // here; if one does (races aside), it is ignored rather than mishandled.
    // Pushes that came in while one of those waited for its reply go first.
    // (A handler may itself make requests — reopening input — which can set
    // more aside, hence the loop.)
    while (!pending_.empty()) {
        uint16_t next = pending_.front();
        pending_.erase(pending_.begin());
        handleActivation(next);
    }
    for (;;) {
        ReplyHeader rep{};
        ssize_t r = ::recv(fd_, &rep, sizeof(rep), MSG_DONTWAIT);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return {};   // drained
            if (errno == EINTR) continue;
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        if (r == 0) {
            // Daemon closed the connection — the seat broker is gone.
            return std::unexpected(std::make_error_code(std::errc::connection_reset));
        }
        if (r != static_cast<ssize_t>(sizeof(rep)) ||
            rep.magic != kMagic || rep.version != kVersion) {
            continue;   // short/garbled datagram — skip it
        }
        handleActivation(rep.reply);
        while (!pending_.empty()) {   // set aside by a handler's own requests
            uint16_t next = pending_.front();
            pending_.erase(pending_.begin());
            handleActivation(next);
        }
    }
}

} // namespace fbx::xserver
