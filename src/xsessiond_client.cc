// Client side of xsessiond. Connects to the daemon's AF_UNIX SOCK_SEQPACKET
// socket to (a) verify a password one-shot (authViaXsessiond) and (b) hold a login
// session open for its lifetime (XsessiondSession). Runs in the unprivileged
// compositor; the daemon does the PAM/utmpx work as root. See
// docs/xsessiond-design.md and xserver/xsessiond_protocol.h.

#include "xserver/pin.h"
#include "xserver/auth_helper.h"
#include "xserver/priv_broker.h"
#include "xserver/xsessiond_session.h"
#include "xserver/xsessiond_protocol.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace fbx::xserver {

using namespace fbx::xserver::xsessiond;

namespace {

std::string xsessiond_socket_path() {
    if (const char* env = ::getenv(kSocketPathEnv); env && env[0]) return env;
    return kDefaultSocketPath;
}

// Connect a fresh SEQPACKET socket to the daemon. Returns -1 if unreachable.
int xsessiond_connect() noexcept {
    const std::string path = xsessiond_socket_path();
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

// Send one request datagram (header + up to two variable fields). The message
// buffer is scrubbed after sending so secrets don't linger. Returns false on a
// short/failed write.
bool xsessiond_send(int fd, Opcode op, uint32_t serial,
                const std::string& f1, const std::string& f2) noexcept {
    RequestHeader hdr{};
    hdr.magic      = kMagic;
    hdr.version    = kVersion;
    hdr.opcode     = static_cast<uint16_t>(op);
    hdr.serial     = serial;
    hdr.field1_len = static_cast<uint32_t>(f1.size());
    hdr.field2_len = static_cast<uint32_t>(f2.size());

    std::string msg;
    msg.reserve(sizeof(hdr) + f1.size() + f2.size());
    msg.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    msg.append(f1);
    msg.append(f2);

    // MSG_EOR delimits the SEQPACKET record; without it FreeBSD coalesces
    // back-to-back sends into one recvmsg (see IpcSocket::sendMessage).
    ssize_t w = ::send(fd, msg.data(), msg.size(), MSG_NOSIGNAL | MSG_EOR);
    ::explicit_bzero(msg.data(), msg.size());   // (memset before the end of its life may be left out)
    return w == static_cast<ssize_t>(msg.size());
}

// Read one reply datagram and check it matches the expected reply type.
// Returns the reply's result field, or a negative sentinel on any error.
constexpr int32_t kReplyError = -1000;
int32_t xsessiond_recv(int fd, Reply expect) noexcept {
    ReplyHeader rep{};
    ssize_t r = ::recv(fd, &rep, sizeof(rep), 0);
    if (r != static_cast<ssize_t>(sizeof(rep))) return kReplyError;
    if (rep.magic != kMagic || rep.version != kVersion) return kReplyError;
    if (rep.reply != static_cast<uint16_t>(expect)) return kReplyError;
    return rep.result;
}

} // namespace

static int launchSigned(int fd, const char* user) noexcept;

int authViaXsessiond(const char* user, const char* password) noexcept {
    if (!user || !*user) return -1;
    const std::string user_s = user;
    const std::string pass_s = password ? password : "";
    if (user_s.size() > kMaxField || pass_s.size() > kMaxField) return -1;

    int fd = xsessiond_connect();
    if (fd < 0) return -1;  // daemon not running → caller falls back
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};

    if (!xsessiond_send(fd, Opcode::Authenticate, 1, user_s, pass_s)) return -1;
    int32_t res = xsessiond_recv(fd, Reply::AuthResult);
    if (res == kReplyError) return -1;
    return res == 1 ? 1 : 0;
}

int32_t pinViaXsessiond(const char* user, const char* pin) noexcept {
    namespace pn = fbx::xserver::pin;
    const int32_t none = pn::answer({pn::May::NotSet, 0});
    if (!user || !*user) return none;
    const std::string user_s = user;
    std::string pin_s = pin ? pin : "";
    if (user_s.size() > kMaxField || pin_s.size() > kMaxField) return none;
    int fd = xsessiond_connect();
    if (fd < 0) return none;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    const bool sent = xsessiond_send(fd, Opcode::AuthenticatePin, 1, user_s, pin_s);
    ::explicit_bzero(pin_s.data(), pin_s.size());
    if (!sent) return none;
    const int32_t r = xsessiond_recv(fd, Reply::AuthResult);
    return r == kReplyError ? none : r;
}

int launchViaXsessiond(const char* user, const char* password) noexcept {
    if (!user || !*user) return 0;
    const std::string user_s = user;
    std::string pass_s = password ? password : "";
    if (user_s.size() > kMaxField || pass_s.size() > kMaxField) return 0;

    int fd = xsessiond_connect();
    if (fd < 0) return -1;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};

    const bool sent = xsessiond_send(fd, Opcode::Authenticate, 1, user_s, pass_s);
    std::fill(pass_s.begin(), pass_s.end(), '\0'); pass_s.clear();
    if (!sent) return -1;
    const int32_t auth = xsessiond_recv(fd, Reply::AuthResult);
    if (auth == kReplyError) return -1;
    if (auth != 1) return 0;
    return launchSigned(fd, user);
}

int launchViaXsessiondPin(const char* user, const char* pin, int32_t& answer) noexcept {
    namespace pn = fbx::xserver::pin;
    answer = pn::answer({pn::May::NotSet, 0});
    if (!user || !*user || !pin || !*pin) return 0;
    const std::string user_s = user;
    std::string pin_s = pin;
    if (user_s.size() > kMaxField || pin_s.size() > kMaxField) return 0;
    int fd = xsessiond_connect();
    if (fd < 0) return -1;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    const bool sent = xsessiond_send(fd, Opcode::AuthenticatePin, 1, user_s, pin_s);
    ::explicit_bzero(pin_s.data(), pin_s.size());
    if (!sent) return -1;
    const int32_t r = xsessiond_recv(fd, Reply::AuthResult);
    if (r == kReplyError) return -1;
    answer = r;
    if (r != pn::kRight) return 0;
    return launchSigned(fd, user);
}

// After a right password or PIN on `fd`: that person's desktop started, or theirs behind
// brought back.
static int launchSigned(int fd, const char* user) noexcept {
    if (!xsessiond_send(fd, Opcode::LaunchSession, 2, {}, {})) return -1;
    int32_t r = xsessiond_recv(fd, Reply::SessionResult);
    if (r == -EEXIST) {                 // theirs is open, behind: that one comes back
        if (!xsessiond_send(fd, Opcode::SwitchTo, 3, {}, {})) return -1;
        r = xsessiond_recv(fd, Reply::SessionResult);
    }
    if (r == -EUSERS) {
        std::fprintf(stderr, "[auth] as many are signed in as may be: no desktop for %s\n", user);
        return kTooManySignedIn;
    }
    if (r != 1) std::fprintf(stderr, "[auth] xsessiond won't start %s's desktop (%d)\n", user, r);
    return r == 1 ? 1 : 0;
}

std::vector<std::string> signedInViaXsessiond() noexcept {
    std::vector<std::string> who;
    const int fd = xsessiond_connect();
    if (fd < 0) return who;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    if (!xsessiond_send(fd, Opcode::Sessions, 4, {}, {})) return who;
    char buf[sizeof(ReplyHeader) + kMaxField];
    const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
    if (r < static_cast<ssize_t>(sizeof(ReplyHeader))) return who;
    ReplyHeader rep{};
    std::memcpy(&rep, buf, sizeof(rep));
    if (rep.magic != kMagic || rep.version != kVersion || rep.reply != static_cast<uint16_t>(Reply::Sessions) ||
        rep.result < 0 || static_cast<size_t>(rep.result) > static_cast<size_t>(r) - sizeof(rep))
        return who;
    try {
        std::string_view names(buf + sizeof(rep), static_cast<size_t>(rep.result));
        for (size_t at; (at = names.find('\n')) != std::string_view::npos; names.remove_prefix(at + 1))
            if (at > 0) who.emplace_back(names.substr(0, at));
    } catch (...) {}
    return who;
}

int32_t othersSignedInViaXsessiond() noexcept {
    const int fd = xsessiond_connect();
    if (fd < 0) return -ENOTCONN;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    if (!xsessiond_send(fd, Opcode::Others, 8, {}, {})) return -EIO;
    const int32_t r = xsessiond_recv(fd, Reply::SeatResult);
    return r == kReplyError ? -EIO : r;
}

// ── XsessiondSession ──────────────────────────────────────────────────────────────

std::unique_ptr<XsessiondSession> XsessiondSession::open(const char* user,
                                                 const char* password,
                                                 pid_t leader) noexcept {
    if (!user || !*user) return nullptr;
    const std::string user_s = user;
    std::string pass_s = password ? password : "";
    if (user_s.size() > kMaxField || pass_s.size() > kMaxField) return nullptr;

    int fd = xsessiond_connect();
    if (fd < 0) return nullptr;

    bool ok = xsessiond_send(fd, Opcode::Authenticate, 1, user_s, pass_s);
    std::fill(pass_s.begin(), pass_s.end(), '\0'); pass_s.clear();
    if (!ok || xsessiond_recv(fd, Reply::AuthResult) != 1) { ::close(fd); return nullptr; }

    // StartSession, carrying the session-leader pid for utmpx accounting.
    uint32_t pid = static_cast<uint32_t>(leader);
    std::string leader_field(reinterpret_cast<const char*>(&pid), sizeof(pid));
    if (!xsessiond_send(fd, Opcode::StartSession, 2, leader_field, {}) ||
        xsessiond_recv(fd, Reply::SessionResult) != 1) {
        ::close(fd);
        return nullptr;
    }
    // Hold the connection open — closing it logs the session out.
    return std::unique_ptr<XsessiondSession>(new XsessiondSession(fd));
}

void XsessiondSession::end() noexcept {
    if (fd_ < 0) return;
    (void)xsessiond_send(fd_, Opcode::EndSession, 3, {}, {});
    (void)xsessiond_recv(fd_, Reply::SessionResult);
    ::close(fd_);
    fd_ = -1;
}

XsessiondSession::~XsessiondSession() { end(); }

// ── Privilege broker (phase 3) ──────────────────────────────────────────────────

namespace {
void (*g_on_needs_admin)(std::string_view) = nullptr;
}

void setOnNeedsAdministrator(void (*fn)(std::string_view verb)) noexcept { g_on_needs_admin = fn; }

int runPrivilegedOp(std::string_view verb, std::string_view arg) noexcept {
    if (verb.empty() || verb.size() > kMaxField || arg.size() > kMaxField)
        return kBrokerUnreachable;   // malformed → treat as unavailable; caller falls back

    int fd = xsessiond_connect();
    if (fd < 0) return kBrokerUnreachable;   // daemon not running
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};

    std::string own(arg);                       // (some carry a password)
    const bool sent = xsessiond_send(fd, Opcode::RunPrivilegedOp, 1, std::string(verb), own);
    ::explicit_bzero(own.data(), own.size());
    if (!sent) return kBrokerUnreachable;
    int32_t res = xsessiond_recv(fd, Reply::PrivilegedResult);
    if (res == kReplyError) return kBrokerUnreachable;
    if (res == kNeedsAdministrator && g_on_needs_admin) g_on_needs_admin(verb);
    return res;   // 0 ok, or a negative errno from the daemon
}

} // namespace fbx::xserver
