// xsessiond — unified seat + session daemon (phase 1: authentication).
//
// See core/xserver/docs/xsessiond-design.md. Phase 1 hosts the PAM check in a
// persistent root daemon so the unprivileged compositor can verify a password
// without a per-check setuid exec (it superseded the setuid xauthcheck helper,
// since removed). Phase 2a adds device brokering (fd passing over
// SCM_RIGHTS). It is also the seat daemon (seatd's job): on TakeSeat it owns
// the compositor's VT — process-controlled switching, graphics mode, raw
// keyboard — drops DRM master and revokes input when the user switches away,
// gives master back on return, and restores the console when the compositor
// exits or crashes (SeatController in xsessiond_seat.h, NativeSeatOps below).
//
// Model: a root daemon listens on an AF_UNIX SOCK_SEQPACKET socket and
// multiplexes all connections in a single process with a poll() event loop,
// holding one Session per connection fd. (It began as accept-fork — one child
// per connection — but phase 2b needs a *single* process that owns the seat and
// the active-session set so it can drop/reacquire DRM master across sessions on
// a VT switch; that can't work with isolated per-connection children. The
// event-loop groundwork landed ahead of the live-seat DRM/VT work.) Each
// message is processed non-blocking-ish per readable fd; a slow PAM stack can
// briefly stall the loop — acceptable for the current single-seat reality, and
// session *spawn* (phase 1c) will fork+exec rather than block. Runs as root; the
// compositor and everything above it stay unprivileged.

#include "xserver/xsessiond_protocol.h"
#include "xserver/xsessiond_seat.h"
#include "xserver/priv_ops.h"
#include "xserver/adblock_apply.h"
#include "xserver/peer_identity.h"

#include <security/pam_appl.h>
#include <sys/consio.h>
#include <sys/ioccom.h>
#include <sys/kbio.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <dev/evdev/input.h>
#include <time.h>
#include <sys/wait.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <pwd.h>
#include <optional>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utmpx.h>
#include <vector>

extern "C" {
#include <libseat.h>   // phase 2b (opt-in): run as a libseat client of real seatd
}

extern char** environ;

namespace {

using namespace fbx::xserver::xsessiond;

// Device-node allowlist (phase 2a). A brokered OpenDevice may only hand out fds
// for real seat devices, never arbitrary files — the path is realpath()'d and
// must sit under one of these prefixes. Defaults to the DRM + evdev dirs; a
// test/dev override (XSESSIOND_DEV_PREFIX, read before env scrub) replaces them
// and relaxes the char-device requirement so the fd-passing path can be
// exercised headlessly against a scratch file. Set once in main().
std::vector<std::string> g_dev_prefixes;
bool g_dev_strict = true;   // require S_ISCHR on opened nodes (off in test mode)

// Phase 2b libseat-client state (opt-in, XSESSIOND_LIBSEAT). Declared early so
// session_teardown() can release seatd leases. Default off — g_libseat stays
// null and every libseat branch is skipped, preserving the phase-2a behavior.
libseat* g_libseat        = nullptr;
bool     g_libseat_active = false;
int      g_disable_pending = 0;   // outstanding DisableAcks before we ack seatd

// Setuid/daemon hygiene: never trust an inherited environment (PATH, IFS, LD_*,
// locale) — PAM and libc may consult it. Rebuild a minimal, fixed one.
void scrub_environment() {
    static char* empty[] = {nullptr};
    environ = empty;
    setenv("PATH", "/usr/bin:/bin:/usr/local/bin", 1);
}

// Per-connection state: a connection carries exactly one session. Authenticate
// creates the PAM handle and (on success) keeps it open so a following
// StartSession can open the PAM session + write the utmpx login record. The
// handle is torn down when the connection closes (see handle_connection).
struct Session {
    pam_handle_t* pamh = nullptr;
    std::string   pw;                 // backing store for the conv; cleared post-auth
    std::string   user;
    bool          peer_ok = false;    // the peer is an allowed compositor (see peer_allowed)
    bool          authed = false;
    bool          open   = false;
    char          ut_id[8] = {};
    pid_t         leader = 0;
    // Devices leased to this connection (id → daemon-side fd). Closed on
    // CloseDevice or connection teardown. The peer holds its own SCM_RIGHTS copy.
    std::map<int,int> devices;
    // What each leased device is (native seat: DRM loses master and input is
    // revoked while switched away). Same keys as devices.
    std::map<int,char> kinds;          // 'd' DRM, 'i' input, '?' other
    int           next_dev = 1;
    // libseat mode only (XSESSIOND_LIBSEAT): our device id → seatd's device id,
    // so CloseDevice/teardown can libseat_close_device the right lease.
    std::map<int,int> libseat_ids;
};

constexpr const char* kUtLine = "xsess0";  // synthetic line for the GUI seat

// Answer every PAM prompt with the connection's stored password (same shape as
// authcheck.cc / polkit-agent-helper-1). After authentication pw is cleared, so
// any later session-module prompt simply receives an empty string.
int conv_fn(int num_msg, const struct pam_message** msg,
            struct pam_response** resp, void* appdata) {
    (void)msg;
    if (num_msg <= 0) return PAM_CONV_ERR;
    auto* s = static_cast<Session*>(appdata);
    auto* r = static_cast<struct pam_response*>(
        calloc(static_cast<size_t>(num_msg), sizeof(struct pam_response)));
    if (!r) return PAM_BUF_ERR;
    for (int i = 0; i < num_msg; ++i) {
        r[i].resp_retcode = 0;
        r[i].resp = strdup(s->pw.c_str());
    }
    *resp = r;
    return PAM_SUCCESS;
}

// pam_start + pam_authenticate + pam_acct_mgmt. On success the PAM handle is
// retained (for StartSession); on failure it is ended. Rejects expired/locked
// accounts even with a correct password. The password is scrubbed either way.
bool session_authenticate(Session& s, const std::string& user, const std::string& pass) {
    if (s.pamh) { pam_end(s.pamh, PAM_SUCCESS); s.pamh = nullptr; s.authed = false; }
    s.pw = pass;
    struct pam_conv conv{conv_fn, &s};   // PAM copies fn+appdata (&s stays valid)
    if (pam_start("freebsdx", user.c_str(), &conv, &s.pamh) != PAM_SUCCESS) {
        s.pamh = nullptr;
        std::fill(s.pw.begin(), s.pw.end(), '\0'); s.pw.clear();
        return false;
    }
    int ret = pam_authenticate(s.pamh, 0);
    if (ret == PAM_SUCCESS) ret = pam_acct_mgmt(s.pamh, 0);
    std::fill(s.pw.begin(), s.pw.end(), '\0'); s.pw.clear();
    if (ret != PAM_SUCCESS) { pam_end(s.pamh, ret); s.pamh = nullptr; return false; }
    s.user = user;
    s.authed = true;
    return true;
}

// Write a utmpx USER_PROCESS record so who(1)/w(1)/last(1) see the GUI login.
void utmpx_login(Session& s) {
    struct utmpx u{};
    u.ut_type = USER_PROCESS;
    gettimeofday(&u.ut_tv, nullptr);
    std::strncpy(u.ut_user, s.user.c_str(), sizeof(u.ut_user) - 1);
    std::strncpy(u.ut_line, kUtLine, sizeof(u.ut_line) - 1);
    std::snprintf(s.ut_id, sizeof(s.ut_id), "%x",
                  static_cast<unsigned>(s.leader & 0xffffff));
    std::strncpy(u.ut_id, s.ut_id, sizeof(u.ut_id));
    u.ut_pid = s.leader;
    setutxent(); pututxline(&u); endutxent();
}

void utmpx_logout(Session& s) {
    struct utmpx u{};
    u.ut_type = DEAD_PROCESS;
    gettimeofday(&u.ut_tv, nullptr);
    std::strncpy(u.ut_id, s.ut_id, sizeof(u.ut_id));  // matched by id
    std::strncpy(u.ut_line, kUtLine, sizeof(u.ut_line) - 1);
    u.ut_pid = s.leader;
    setutxent(); pututxline(&u); endutxent();
}

// Establish credentials, open the PAM session, and record the login. Requires a
// prior successful Authenticate on this connection.
bool session_open(Session& s, pid_t leader) {
    if (!s.authed || !s.pamh || s.open) return false;
    s.leader = leader;
    (void)pam_setcred(s.pamh, PAM_ESTABLISH_CRED);
    if (pam_open_session(s.pamh, 0) != PAM_SUCCESS) {
        pam_setcred(s.pamh, PAM_DELETE_CRED);
        return false;
    }
    s.open = true;
    utmpx_login(s);
    return true;
}

void session_close(Session& s) {
    if (!s.open) return;
    utmpx_logout(s);
    pam_close_session(s.pamh, 0);
    pam_setcred(s.pamh, PAM_DELETE_CRED);
    s.open = false;
}

// Full teardown when the connection ends (explicit EndSession or disconnect).
void session_teardown(Session& s) {
    session_close(s);
    if (g_libseat) {                                  // release seatd leases first
        for (auto& [id, ls] : s.libseat_ids) ::libseat_close_device(g_libseat, ls);
        s.libseat_ids.clear();
    }
    for (auto& [id, dfd] : s.devices) ::close(dfd);   // release leased devices
    s.devices.clear();
    s.kinds.clear();
    if (s.pamh) { pam_end(s.pamh, PAM_SUCCESS); s.pamh = nullptr; }
    s.authed = false;
}

// Perform one allowlisted privileged op as root. The caller MUST have passed
// privops::validateOp(verb, arg) first — this re-checks the verb and acts only
// on known ones. No shell, no arbitrary exec: a fixed file write / sysctl per
// verb. Returns 0 on success or a negative errno.
// posix_spawn a FIXED argv (no shell), optionally feeding `stdin_data`, and
// wait. Returns the exit status, or -1.
int runFixed(const char* path, std::vector<const char*> argv, const char* stdin_data = nullptr) {
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    int pipefd[2] = {-1, -1};
    if (stdin_data) {
        if (::pipe(pipefd) != 0) { posix_spawn_file_actions_destroy(&fa); return -1; }
        posix_spawn_file_actions_adddup2(&fa, pipefd[0], STDIN_FILENO);
        posix_spawn_file_actions_addclose(&fa, pipefd[1]);
    }
    pid_t pid = 0;
    int rc = ::posix_spawn(&pid, path, &fa, nullptr, const_cast<char* const*>(argv.data()), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (stdin_data) {
        ::close(pipefd[0]);
        if (rc == 0) (void)!::write(pipefd[1], stdin_data, std::strlen(stdin_data));
        ::close(pipefd[1]);
    }
    if (rc != 0) return -1;
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int32_t perform_privileged(const std::string& verb, const std::string& arg, uid_t caller_uid) {
    using namespace fbx::xserver::privops;
    if (verb == kAdBlockApply) {
        // Only a regular session user's own list (never root's).
        if (caller_uid == 0 || caller_uid == static_cast<uid_t>(-1)) return -EPERM;
        const passwd* pw = ::getpwuid(caller_uid);
        if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') return -ENOENT;
        return fbx::xserver::adblock::applyToHosts(arg == "1", caller_uid, pw->pw_dir, "/etc/hosts");
    }
    if (verb == kResolvConfWrite) {
        int wfd = ::open("/etc/resolv.conf", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (wfd < 0) return -errno;
        ssize_t w = ::write(wfd, arg.data(), arg.size());
        ::close(wfd);
        return (w == static_cast<ssize_t>(arg.size())) ? 0 : -EIO;
    }
    if (verb == kAudioDefaultUnit) {
        int unit = ::atoi(arg.c_str());
        if (::sysctlbyname("hw.snd.default_unit", nullptr, nullptr, &unit, sizeof(unit)) != 0)
            return -errno;
        return 0;
    }
    if (verb == kFirewallEnable) {
        // FIXED argv — the (validated "0"/"1") arg only selects -d / -e; it never
        // becomes part of the command line. posix_spawn, no shell. Enabling
        // first reloads /etc/pf.conf, which also undoes firewall.blockin.
        if (arg == "1") {
            // pfctl doesn't load pf itself; -n: fine if it's already loaded.
            if (runFixed("/sbin/kldload", {"kldload", "-n", "pf"}) != 0) return -EIO;
            // The system ruleset, or none at all — either way any block-all
            // ruleset from firewall.blockin is replaced.
            int lr = ::access("/etc/pf.conf", R_OK) == 0
                   ? runFixed("/sbin/pfctl", {"pfctl", "-f", "/etc/pf.conf"})
                   : runFixed("/sbin/pfctl", {"pfctl", "-F", "rules"});
            if (lr != 0) return -EIO;
        }
        int rc = runFixed("/sbin/pfctl", {"pfctl", arg == "1" ? "-e" : "-d"});
        // pfctl -e/-d fails if pf already is in that state; that's success here.
        return (rc == 0 || rc == 1) ? 0 : -EIO;
    }
    if (verb == kFirewallBlockIn) {
        // A FIXED ruleset (nothing from the client): loopback untouched,
        // everything inbound blocked except replies to our own traffic and DHCP
        // offers (so the lease still renews).
        static constexpr char kBlockIn[] =
            "set skip on lo0\n"
            "block in all\n"
            "pass in proto udp from any port 67 to any port 68\n"
            "pass out all keep state\n";
        if (runFixed("/sbin/kldload", {"kldload", "-n", "pf"}) != 0) return -EIO;
        if (runFixed("/sbin/pfctl", {"pfctl", "-f", "-"}, kBlockIn) != 0) return -EIO;
        int rc = runFixed("/sbin/pfctl", {"pfctl", "-e"});
        return (rc == 0 || rc == 1) ? 0 : -EIO;
    }
    if (verb == kWlanState) {
        // "wlanN:0|1" → ifconfig wlanN down|up. The name is validated to
        // wlan<digits>, passed as its own argv element.
        std::string ifname = arg.substr(0, arg.find(':'));
        return runFixed("/sbin/ifconfig", {"ifconfig", ifname.c_str(), arg.back() == '1' ? "up" : "down"}) == 0
               ? 0 : -EIO;
    }
    if (verb == kKmodUnload) {
        // `kldunload -n <name>`. The name is validated ([A-Za-z0-9._-], alnum
        // first) and passed as its own argv element after -n, so it can be
        // neither a flag nor a shell injection.
        char* const argv[] = { const_cast<char*>("kldunload"), const_cast<char*>("-n"),
                               const_cast<char*>(arg.c_str()), nullptr };
        pid_t pid = 0;
        int rc = ::posix_spawn(&pid, "/sbin/kldunload", nullptr, nullptr, argv, environ);
        if (rc != 0) return -rc;
        int status = 0;
        if (::waitpid(pid, &status, 0) < 0) return -errno;
        return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -EIO;
    }
    if (verb == kServiceStart || verb == kServiceStop || verb == kZfsScrub ||
        verb == kBeActivate   || verb == kBeDestroy  || verb == kJailRemove) {
        // FIXED program + subcommand per verb; the validated name/jid is passed as
        // its own argv element (no shell, can't be a flag — see validateOp).
        const char* path = nullptr;
        std::vector<const char*> argv;
        if (verb == kServiceStart || verb == kServiceStop) {
            path = "/usr/sbin/service";
            argv = { "service", arg.c_str(), verb == kServiceStart ? "start" : "stop" };
        } else if (verb == kZfsScrub) {
            path = "/sbin/zpool";
            argv = { "zpool", "scrub", arg.c_str() };
        } else if (verb == kBeActivate || verb == kBeDestroy) {
            path = "/sbin/bectl";
            argv = { "bectl", verb == kBeActivate ? "activate" : "destroy", arg.c_str() };
        } else {
            path = "/usr/sbin/jail";
            argv = { "jail", "-r", arg.c_str() };
        }
        argv.push_back(nullptr);
        pid_t pid = 0;
        int rc = ::posix_spawn(&pid, path, nullptr, nullptr,
                               const_cast<char* const*>(argv.data()), environ);
        if (rc != 0) return -rc;
        int status = 0;
        if (::waitpid(pid, &status, 0) < 0) return -errno;
        return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -EIO;
    }
    return -EINVAL;
}

void send_reply(int fd, uint32_t serial, Reply reply, int32_t result) {
    ReplyHeader h{};
    h.magic  = kMagic;
    h.version = kVersion;
    h.reply  = static_cast<uint16_t>(reply);
    h.serial = serial;
    h.result = result;
    // MSG_EOR delimits the SEQPACKET record; without it FreeBSD coalesces
    // back-to-back replies into one recvmsg (see IpcSocket::sendMessage).
    (void)::send(fd, &h, sizeof(h), MSG_NOSIGNAL | MSG_EOR);
}

// Send a Device reply carrying an open fd in the ancillary SCM_RIGHTS buffer.
// The peer receives its own copy of the descriptor. result = the device id.
void send_device_fd(int fd, uint32_t serial, int32_t id, int passfd) {
    ReplyHeader h{};
    h.magic  = kMagic;
    h.version = kVersion;
    h.reply  = static_cast<uint16_t>(Reply::Device);
    h.serial = serial;
    h.result = id;

    struct iovec io{ &h, sizeof(h) };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u{};
    struct msghdr m{};
    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = u.buf;
    m.msg_controllen = sizeof(u.buf);
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type  = SCM_RIGHTS;
    c->cmsg_len   = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(c), &passfd, sizeof(int));
    // MSG_EOR delimits the SEQPACKET record (carries the SCM_RIGHTS fd with it);
    // without it FreeBSD coalesces this with adjacent replies (see sendMessage).
    (void)::sendmsg(fd, &m, MSG_NOSIGNAL | MSG_EOR);
}

// Canonicalise + allowlist-check a device path. Returns the resolved absolute
// path on success; on failure returns "" and sets err to a negative errno. The
// path must resolve (realpath, so symlinks/".." can't escape) under an allowed
// prefix, so a caller can't coax the root daemon into opening, say,
// /etc/master.passwd. Shared by the raw-open and libseat-client paths.
std::string device_resolve(const std::string& path, int& err) {
    err = 0;
    if (path.empty() || path.size() >= PATH_MAX) { err = -EINVAL; return {}; }
    char resolved[PATH_MAX];
    if (!::realpath(path.c_str(), resolved)) { err = -(errno ? errno : EINVAL); return {}; }
    std::string rp(resolved);
    for (const auto& pre : g_dev_prefixes)
        if (rp.size() >= pre.size() && rp.compare(0, pre.size(), pre) == 0) return rp;
    err = -EACCES;
    return {};
}

// What a resolved device node is: 'd' DRM, 'i' input (evdev), '?' other. By
// directory on a real seat; by name too, so the test override (a scratch
// directory) can stand in "card0" / "event0" files for the native-seat test.
char device_kind(const std::string& rp) {
    const std::string base = rp.substr(rp.rfind('/') + 1);
    if (rp.starts_with("/dev/input/") || base.starts_with("event")) return 'i';
    if (rp.starts_with("/dev/drm/") || rp.starts_with("/dev/dri/") || base.starts_with("card"))
        return 'd';
    return '?';
}

// Open an allowlisted device node directly (default / phase-2a path). Returns an
// open fd, or a negative errno. In strict (production) mode the target must be a
// char device (DRM/evdev); the test override relaxes that to pass a scratch file.
int device_open(const std::string& path, char& kind) {
    int err = 0;
    std::string rp = device_resolve(path, err);
    if (rp.empty()) return err;
    kind = device_kind(rp);
    // O_NONBLOCK is required: libinput opens evdev nodes non-blocking (it passes
    // O_NONBLOCK in the open_restricted flags) and reads them edge-triggered — a
    // blocking evdev fd makes libinput_udev_assign_seat()/dispatch() hang on the
    // first read with no pending events, which stalls the whole compositor startup.
    // DRM fds are also fine non-blocking (page-flip events are read edge-triggered
    // from the event loop). This matches what seatd/libseat hand out. The flags the
    // client's open_restricted requested are lost across the IPC, so apply the seat
    // daemon's standard set here.
    int dfd = ::open(rp.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (dfd < 0) return -(errno ? errno : EACCES);
    if (g_dev_strict) {
        struct stat st{};
        if (::fstat(dfd, &st) != 0 || !S_ISCHR(st.st_mode)) {
            ::close(dfd);
            return -EACCES;
        }
    }
    return dfd;
}

// --- Phase 2b: libseat-client mode (opt-in, XSESSIOND_LIBSEAT) ---------------
// When enabled the daemon is itself a libseat client of real seatd, so brokered
// DRM fds carry proper master and seatd's VT-switch activation can be relayed to
// the compositor. Default OFF (g_libseat stays null → device_open() raw path,
// today's exact behavior). This path is compile-verified but must be validated
// on the live seat (Stage C) — it can't run headlessly (opening a seat grabs the
// seat). See docs/xsessiond-design.md §4b, §6. (g_libseat/g_libseat_active/
// g_disable_pending are declared earlier so session_teardown() can see them.)
std::unordered_map<int, Session>* g_sessions = nullptr;  // set in main(), for callbacks

// libseat-client open: seatd opens the (already allowlisted) node and returns a
// properly-mastered fd. Returns fd (>=0) and sets libseat_id, or a negative errno.
int device_open_seatd(const std::string& path, int& libseat_id, char& kind) {
    libseat_id = -1;
    int err = 0;
    std::string rp = device_resolve(path, err);
    if (rp.empty()) return err;
    kind = device_kind(rp);
    int fd = -1;
    int id = ::libseat_open_device(g_libseat, rp.c_str(), &fd);
    if (id < 0 || fd < 0) { if (fd >= 0) ::close(fd); return -(errno ? errno : EACCES); }
    libseat_id = id;
    return fd;
}

// Push an unsolicited SeatDisable/SeatEnable to every connection that currently
// holds a leased device (i.e. the compositor owning the seat). Returns the count
// notified, which bounds how many DisableAcks we then wait for.
int push_activation(Reply which) {
    if (!g_sessions) return 0;
    int n = 0;
    for (auto& [cfd, s] : *g_sessions) {
        if (s.devices.empty()) continue;
        ReplyHeader h{};
        h.magic = kMagic; h.version = kVersion;
        h.reply = static_cast<uint16_t>(which); h.serial = kPushSerial; h.result = 0;
        // MSG_EOR delimits the SEQPACKET record (see IpcSocket::sendMessage).
        (void)::send(cfd, &h, sizeof(h), MSG_NOSIGNAL | MSG_EOR);
        ++n;
    }
    return n;
}

void on_libseat_enable(libseat* /*seat*/, void* /*data*/) {
    g_libseat_active = true;
    push_activation(Reply::SeatEnable);
}

void on_libseat_disable(libseat* seat, void* /*data*/) {
    g_libseat_active = false;
    // Tell the compositor(s) to quiesce the GPU; only ack the disable down to
    // seatd once they confirm (DisableAck) so DRM master isn't yanked mid-flip.
    g_disable_pending = push_activation(Reply::SeatDisable);
    if (g_disable_pending == 0) ::libseat_disable_seat(seat);   // nobody to wait on
}

libseat_seat_listener g_libseat_listener = {
    .enable_seat  = on_libseat_enable,
    .disable_seat = on_libseat_disable,
};

// --- Native seat: xsessiond does seatd's job itself ---------------------------
// The VT-switch state machine is SeatController (xsessiond_seat.h); these are
// the system calls behind it. The kernel asks for and returns the VT with
// signals (VT_PROCESS: SIGUSR1 = release, SIGUSR2 = acquire), which reach the
// poll loop through a self-pipe. Not used in libseat mode (seatd owns the VT).

constexpr unsigned long kDrmSetMaster  = _IO('d', 0x1e);   // DRM_IOCTL_SET_MASTER
constexpr unsigned long kDrmDropMaster = _IO('d', 0x1f);   // DRM_IOCTL_DROP_MASTER

int g_sig_pipe[2] = {-1, -1};   // [0] read in the poll loop, [1] written by handlers

void on_vt_signal(int sig) {
    const int saved = errno;
    // R = release the VT, A = it's ours again, T = stop (SIGTERM/SIGINT).
    const char c = sig == SIGUSR1 ? 'R' : sig == SIGUSR2 ? 'A' : 'T';
    (void)!::write(g_sig_pipe[1], &c, 1);
    errno = saved;
}

int64_t now_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Test mode (XSESSIOND_FAKE_VT=<log file>, read before env scrub): no console
// is touched; each VT action is appended to the log as one line so the smoke
// test can follow the handshake. Device ioctls still run (and fail harmlessly
// on the scratch files) but are logged too.
std::string g_fake_vt_log;

void fake_log(const char* line) {
    int f = ::open(g_fake_vt_log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (f < 0) return;
    std::string l = std::string(line) + "\n";
    (void)!::write(f, l.data(), l.size());
    ::close(f);
}

// The VT a connection's process runs on (its controlling tty), or 0 if it has
// none or it isn't a console VT (started from ssh, or by rc without a tty).
int peer_vt(int fd) {
    const pid_t pid = fbx::xserver::peer::pid(fd);
    if (pid <= 0) return 0;
    struct kinfo_proc kp{};
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    if (::sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len != sizeof(kp) ||
        kp.ki_tdev == NODEV)
        return 0;
    char name[64];
    if (!::devname_r(kp.ki_tdev, S_IFCHR, name, sizeof(name))) return 0;
    return vtFromTtyName(name);
}

class NativeSeatOps final : public SeatOps {
public:
    bool takeVt(int owner_fd) override {
        if (!g_fake_vt_log.empty()) { fake_log("take"); return true; }
        // The compositor's own VT (where startx ran) — never someone else's
        // console. With no VT of its own, the one the user is looking at.
        // VT numbers are 1-based; ttyv names are hex.
        int ctl = ::open("/dev/ttyv0", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (ctl < 0) { std::perror("xsessiond: open /dev/ttyv0"); return false; }
        int active = 0;
        const bool got = ::ioctl(ctl, VT_GETACTIVE, &active) == 0 && active >= 1;
        ::close(ctl);
        if (!got) { std::perror("xsessiond: VT_GETACTIVE"); return false; }
        if (const int own = peer_vt(owner_fd); own > 0) {
            if (own != active)
                std::fprintf(stderr, "xsessiond: compositor's VT %d isn't the one in front (%d)\n",
                             own, active);
            active = own;
        }
        char path[32];
        std::snprintf(path, sizeof(path), "/dev/ttyv%x", active - 1);
        int fd = ::open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd < 0) { std::perror("xsessiond: open VT"); return false; }

        saved_kbmode_ = K_XLATE;
        (void)::ioctl(fd, KDGKBMODE, &saved_kbmode_);
        // frsig must be a valid signal on FreeBSD (it's otherwise unused):
        // SIGIO, which main() ignores.
        struct vt_mode vm{};
        vm.mode = VT_PROCESS;
        vm.relsig = SIGUSR1;
        vm.acqsig = SIGUSR2;
        vm.frsig = SIGIO;
        if (::ioctl(fd, VT_SETMODE, &vm) != 0) {
            std::perror("xsessiond: VT_SETMODE");
            ::close(fd);
            return false;
        }
        // Graphics: the console stops drawing over the display. K_CODE: keys
        // stop reaching the tty as text (FreeBSD has no K_OFF), so nothing typed
        // into the desktop — a password — leaks into the shell on this VT.
        if (::ioctl(fd, KDSETMODE, KD_GRAPHICS) != 0) std::perror("xsessiond: KD_GRAPHICS");
        if (::ioctl(fd, KDSKBMODE, K_CODE) != 0)     std::perror("xsessiond: K_CODE");
        vt_fd_ = fd;
        vt_num_ = active;
        std::fprintf(stderr, "xsessiond: took VT %d\n", active);
        return true;
    }

    void restoreVt() override {
        if (!g_fake_vt_log.empty()) { fake_log("restore"); return; }
        if (vt_fd_ < 0) return;
        (void)::ioctl(vt_fd_, KDSKBMODE, saved_kbmode_ == K_CODE ? K_XLATE : saved_kbmode_);
        (void)::ioctl(vt_fd_, KDSETMODE, KD_TEXT);
        struct vt_mode vm{};
        vm.mode = VT_AUTO;
        (void)::ioctl(vt_fd_, VT_SETMODE, &vm);
        ::close(vt_fd_);
        std::fprintf(stderr, "xsessiond: gave VT %d back to the console\n", vt_num_);
        vt_fd_ = -1;
        vt_num_ = 0;
    }

    void allowRelease() override {
        if (!g_fake_vt_log.empty()) { fake_log("release"); return; }
        if (vt_fd_ >= 0 && ::ioctl(vt_fd_, VT_RELDISP, VT_TRUE) != 0)
            std::perror("xsessiond: VT_RELDISP(release)");
    }

    void ackAcquire() override {
        if (!g_fake_vt_log.empty()) { fake_log("acquire"); return; }
        if (vt_fd_ >= 0 && ::ioctl(vt_fd_, VT_RELDISP, VT_ACKACQ) != 0)
            std::perror("xsessiond: VT_RELDISP(ack)");
    }

    int activateVt(int n) override {
        if (!g_fake_vt_log.empty()) {
            char l[32]; std::snprintf(l, sizeof(l), "activate %d", n); fake_log(l);
            return 0;
        }
        if (vt_fd_ < 0) return -ENODEV;
        return ::ioctl(vt_fd_, VT_ACTIVATE, n) == 0 ? 0 : -errno;
    }

    void quiesceDevices(int owner_fd) override {
        Session* s = session(owner_fd);
        if (!s) return;
        for (auto it = s->devices.begin(); it != s->devices.end();) {
            const int id = it->first, dfd = it->second;
            const char kind = s->kinds[id];
            if (kind == 'd') {
                // Master is held by the open file, which our copy shares with
                // the compositor's: dropping it here drops it for both.
                if (::ioctl(dfd, kDrmDropMaster, 0) != 0 && g_fake_vt_log.empty())
                    std::perror("xsessiond: DRM_IOCTL_DROP_MASTER");
                if (!g_fake_vt_log.empty()) log_dev("drop-master", id);
                ++it;
            } else if (kind == 'i') {
                // Revoked for the compositor's copy too: a session in the
                // background can't read keystrokes. Revoked fds are dead, so
                // the lease ends here; the compositor reopens on SeatEnable.
                if (::ioctl(dfd, EVIOCREVOKE, 0) != 0 && g_fake_vt_log.empty())
                    std::perror("xsessiond: EVIOCREVOKE");
                if (!g_fake_vt_log.empty()) log_dev("revoke", id);
                ::close(dfd);
                s->kinds.erase(id);
                it = s->devices.erase(it);
            } else {
                ++it;
            }
        }
    }

    void resumeDevices(int owner_fd) override {
        Session* s = session(owner_fd);
        if (!s) return;
        for (const auto& [id, dfd] : s->devices) {
            if (s->kinds[id] != 'd') continue;
            if (::ioctl(dfd, kDrmSetMaster, 0) != 0 && g_fake_vt_log.empty())
                std::perror("xsessiond: DRM_IOCTL_SET_MASTER");
            if (!g_fake_vt_log.empty()) log_dev("set-master", id);
        }
    }

    bool push(int owner_fd, Reply which) override {
        ReplyHeader h{};
        h.magic = kMagic; h.version = kVersion;
        h.reply = static_cast<uint16_t>(which); h.serial = kPushSerial; h.result = 0;
        // MSG_EOR delimits the SEQPACKET record (see IpcSocket::sendMessage).
        return ::send(owner_fd, &h, sizeof(h), MSG_NOSIGNAL | MSG_EOR) ==
               static_cast<ssize_t>(sizeof(h));
    }

private:
    static Session* session(int fd) {
        if (!g_sessions) return nullptr;
        auto it = g_sessions->find(fd);
        return it == g_sessions->end() ? nullptr : &it->second;
    }
    static void log_dev(const char* what, int id) {
        char l[48]; std::snprintf(l, sizeof(l), "%s %d", what, id); fake_log(l);
    }

    int vt_fd_ = -1;
    int vt_num_ = 0;
    int saved_kbmode_ = K_XLATE;
};

NativeSeatOps   g_seat_ops;
SeatController  g_seat{g_seat_ops};

// Process one received datagram for a connection. Returns false if the
// connection should be closed (bad framing → fail closed); true to keep it open.
// The event loop owns the recv() and the teardown; this is pure per-message
// dispatch over the connection's Session (a stable reference into the session
// map — see main()).
// Only the compositor may use this daemon. The socket is world-reachable
// (0666), and everything it offers — password checks, seat devices (an evdev
// fd reads every keystroke), the root broker — was open to any local process
// of any user. A connection is served only if its peer runs one of the
// compositor binaries in XSESSIOND_COMPOSITOR (':'-separated absolute paths;
// default: the installed freebsdx / xserver), checked by the peer's pid → executable.
static std::vector<std::string> g_allowed_compositors;   // real paths

// Read before scrub_environment() wipes environ.
static void load_allowed_compositors() {
    const char* env = ::getenv("XSESSIOND_COMPOSITOR");
    std::string list = (env && env[0]) ? env : "/usr/local/bin/freebsdx:/usr/local/bin/xserver";
    size_t start = 0;
    while (start <= list.size()) {
        size_t colon = list.find(':', start);
        if (colon == std::string::npos) colon = list.size();
        std::string path = list.substr(start, colon - start);
        char real[PATH_MAX];
        if (!path.empty() && path[0] == '/' && ::realpath(path.c_str(), real))
            g_allowed_compositors.emplace_back(real);
        start = colon + 1;
    }
}

static bool peer_allowed(int fd) {
    const std::string exe = fbx::xserver::peer::executable(fd);
    return !exe.empty() &&
           std::find(g_allowed_compositors.begin(), g_allowed_compositors.end(), exe) !=
               g_allowed_compositors.end();
}

bool dispatch_datagram(int fd, Session& s, const unsigned char* buf, size_t n) {
    if (n < sizeof(RequestHeader)) return false;

    RequestHeader hdr{};
    std::memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.magic != kMagic || hdr.version != kVersion) {
        send_reply(fd, hdr.serial, Reply::Error, -EINVAL);
        return false;
    }

    if (!s.peer_ok && static_cast<Opcode>(hdr.opcode) != Opcode::Hello) {
        send_reply(fd, hdr.serial, Reply::Error, -EPERM);
        return true;
    }

    switch (static_cast<Opcode>(hdr.opcode)) {
    case Opcode::Hello:
        send_reply(fd, hdr.serial, Reply::Welcome,
                   kCapAuthenticate | kCapSession | kCapDevice | kCapPrivileged |
                   kCapActivation | (g_libseat ? 0 : kCapVt));
        break;

    case Opcode::Authenticate: {
        // Bounds-check the two trailing fields against the datagram we got.
        if (hdr.field1_len > kMaxField || hdr.field2_len > kMaxField) {
            send_reply(fd, hdr.serial, Reply::Error, -EINVAL);
            break;
        }
        const size_t need = sizeof(RequestHeader) +
                            static_cast<size_t>(hdr.field1_len) + hdr.field2_len;
        if (need > n) {
            send_reply(fd, hdr.serial, Reply::Error, -EINVAL);
            break;
        }
        const unsigned char* p = buf + sizeof(RequestHeader);
        std::string user(reinterpret_cast<const char*>(p), hdr.field1_len);
        std::string pass(reinterpret_cast<const char*>(p + hdr.field1_len),
                         hdr.field2_len);
        bool ok = !user.empty() && session_authenticate(s, user, pass);
        // Scrub the secret from our scratch buffer promptly.
        std::memset(pass.data(), 0, pass.size());
        send_reply(fd, hdr.serial, Reply::AuthResult, ok ? 1 : 0);
        break;
    }

    case Opcode::StartSession: {
        // field1 (optional) = 4-byte session-leader pid for utmpx accounting.
        pid_t leader = 0;
        if (hdr.field1_len == sizeof(uint32_t) &&
            sizeof(RequestHeader) + sizeof(uint32_t) <= n) {
            uint32_t v = 0;
            std::memcpy(&v, buf + sizeof(RequestHeader), sizeof(v));
            leader = static_cast<pid_t>(v);
        }
        bool ok = session_open(s, leader);
        send_reply(fd, hdr.serial, Reply::SessionResult, ok ? 1 : 0);
        break;
    }

    case Opcode::EndSession:
        session_close(s);
        send_reply(fd, hdr.serial, Reply::SessionResult, 1);
        break;

    case Opcode::OpenDevice: {
        if (hdr.field1_len == 0 || hdr.field1_len > kMaxField ||
            sizeof(RequestHeader) + hdr.field1_len > n) {
            send_reply(fd, hdr.serial, Reply::Device, -EINVAL);
            break;
        }
        std::string path(reinterpret_cast<const char*>(buf + sizeof(RequestHeader)),
                         hdr.field1_len);
        // Native seat: only its owner, and only while its VT is in front.
        if (int32_t gate = g_seat.deviceAccess(fd); gate < 0) {
            send_reply(fd, hdr.serial, Reply::Device, gate);
            break;
        }
        int ls_id = -1;
        char kind = '?';
        int dfd = g_libseat ? device_open_seatd(path, ls_id, kind) : device_open(path, kind);
        if (dfd < 0) {                             // negative errno, no fd
            send_reply(fd, hdr.serial, Reply::Device, dfd);
            break;
        }
        int id = s.next_dev++;
        s.devices[id] = dfd;
        s.kinds[id] = kind;
        if (g_libseat) s.libseat_ids[id] = ls_id;
        send_device_fd(fd, hdr.serial, id, dfd);
        break;
    }

    case Opcode::CloseDevice: {
        int id = -1;
        if (hdr.field1_len == sizeof(uint32_t) &&
            sizeof(RequestHeader) + sizeof(uint32_t) <= n) {
            uint32_t v = 0;
            std::memcpy(&v, buf + sizeof(RequestHeader), sizeof(v));
            id = static_cast<int>(v);
        }
        auto it = s.devices.find(id);
        if (it != s.devices.end()) {
            if (auto li = s.libseat_ids.find(id); li != s.libseat_ids.end()) {
                ::libseat_close_device(g_libseat, li->second);  // tell seatd
                s.libseat_ids.erase(li);
            }
            ::close(it->second);                   // our own fd copy
            s.kinds.erase(it->first);
            s.devices.erase(it);
            send_reply(fd, hdr.serial, Reply::DeviceClosed, 1);
        } else {
            send_reply(fd, hdr.serial, Reply::DeviceClosed, 0);
        }
        break;
    }

    case Opcode::DisableAck:
        // The compositor has quiesced the GPU. Once every notified session has
        // acked, hand DRM master back to seatd to let the VT switch complete.
        // No reply — this only unblocks the daemon-side disable handshake.
        if (g_libseat) {
            if (g_disable_pending > 0 && --g_disable_pending == 0)
                ::libseat_disable_seat(g_libseat);
        } else {
            g_seat.onDisableAck(fd);               // native seat
        }
        break;

    case Opcode::TakeSeat:
        // In libseat mode seatd owns the VT: 0 = "not here", the compositor
        // then keeps its own keyboard grab.
        send_reply(fd, hdr.serial, Reply::SeatResult, g_libseat ? 0 : g_seat.take(fd));
        break;

    case Opcode::SwitchVt: {
        int32_t res = -EINVAL;
        if (g_libseat) {
            res = -ENOTSUP;
        } else if (hdr.field1_len == sizeof(uint32_t) &&
                   sizeof(RequestHeader) + sizeof(uint32_t) <= n) {
            uint32_t v = 0;
            std::memcpy(&v, buf + sizeof(RequestHeader), sizeof(v));
            res = g_seat.switchTo(fd, static_cast<int>(v));
        }
        send_reply(fd, hdr.serial, Reply::SeatResult, res);
        break;
    }

    case Opcode::RunPrivilegedOp: {
        // TRUST MODEL (phase 3): the gate is privops::validateOp (fixed verbs +
        // validated args — no arbitrary command) plus the socket's permissions
        // (xsessiond.sock must be reachable only by the seat user). Requiring the
        // connection to be authenticated first is a hardening follow-up (the
        // compositor uses a fresh one-shot connection here).
        if (hdr.field1_len > kMaxField || hdr.field2_len > kMaxField) {
            send_reply(fd, hdr.serial, Reply::Error, -EINVAL);
            break;
        }
        const size_t need = sizeof(RequestHeader) +
                            static_cast<size_t>(hdr.field1_len) + hdr.field2_len;
        if (need > n) { send_reply(fd, hdr.serial, Reply::Error, -EINVAL); break; }
        const unsigned char* p = buf + sizeof(RequestHeader);
        std::string verb(reinterpret_cast<const char*>(p), hdr.field1_len);
        std::string arg(reinterpret_cast<const char*>(p + hdr.field1_len), hdr.field2_len);
        if (!fbx::xserver::privops::validateOp(verb, arg)) {
            send_reply(fd, hdr.serial, Reply::PrivilegedResult, -EINVAL);  // refuse
            break;
        }
        uid_t peer_uid = static_cast<uid_t>(-1);
        gid_t peer_gid = 0;
        if (::getpeereid(fd, &peer_uid, &peer_gid) != 0) peer_uid = static_cast<uid_t>(-1);
        send_reply(fd, hdr.serial, Reply::PrivilegedResult, perform_privileged(verb, arg, peer_uid));
        break;
    }

    default:
        send_reply(fd, hdr.serial, Reply::Error, -ENOSYS);
        break;
    }
    return true;
}

std::string socket_path() {
    if (const char* env = ::getenv(kSocketPathEnv); env && env[0]) return env;
    return kDefaultSocketPath;
}

} // namespace

int main() {
    // Read env-provided config (socket path, device allowlist) BEFORE scrubbing
    // the environment — scrub_environment() wipes environ, so any getenv()
    // afterwards sees nothing.
    const std::string path = socket_path();
    if (const char* p = ::getenv("XSESSIOND_DEV_PREFIX"); p && p[0]) {
        // Test/dev override: broker devices from this prefix, non-strict so a
        // scratch file can be passed for headless fd-passing tests.
        g_dev_prefixes = { p };
        g_dev_strict = false;
    } else {
        // FreeBSD DRM nodes live under /dev/drm/ (e.g. /dev/drm/0); /dev/dri/cardN
        // and /dev/dri/renderDN are compat symlinks into it. Since device_resolve()
        // realpath()s before the prefix check, a request for /dev/dri/card0 resolves
        // to /dev/drm/0 — so /dev/drm/ MUST be on the allowlist or every DRM open is
        // refused with EACCES. /dev/dri/ is kept for Linux layouts / render nodes
        // that don't symlink out. /dev/input/ is evdev. (See the device-layout note
        // in docs/xsessiond-design.md §4a.)
        g_dev_prefixes = { "/dev/drm/", "/dev/dri/", "/dev/input/" };
        g_dev_strict = true;
    }
    // Phase 2b opt-in (read before scrub wipes environ). Enabling this makes the
    // daemon a libseat client of real seatd; leave it unset for today's behavior.
    const bool want_libseat = ::getenv("XSESSIOND_LIBSEAT") != nullptr;
    // Test mode for the native seat: log VT actions instead of doing them.
    if (const char* p = ::getenv("XSESSIOND_FAKE_VT"); p && p[0] == '/') g_fake_vt_log = p;
    load_allowed_compositors();
    scrub_environment();

    // Single process now (no per-connection fork), so no SIGCHLD reaping. Ignore
    // SIGPIPE so a client vanishing mid-reply can't take the daemon down.
    ::signal(SIGPIPE, SIG_IGN);

    // Native seat: the kernel asks for / returns the VT with SIGUSR1 / SIGUSR2
    // (see NativeSeatOps); the handler only writes a byte to this pipe, which
    // the poll loop reads. SIGIO is VT_SETMODE's required-but-unused frsig.
    if (::pipe2(g_sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        std::perror("xsessiond: pipe");
        return 1;
    }
    ::signal(SIGIO, SIG_IGN);
    {
        struct sigaction sa{};
        sa.sa_handler = on_vt_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGUSR1, &sa, nullptr);
        ::sigaction(SIGUSR2, &sa, nullptr);
        // Stopping (service xsessiond stop/restart, shutdown) goes through the
        // loop too, so the console is handed back instead of left raw.
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGINT, &sa, nullptr);
    }

    int lfd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd < 0) { std::perror("xsessiond: socket"); return 1; }

    ::unlink(path.c_str());  // clear a stale socket from a previous run
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "xsessiond: socket path too long: %s\n", path.c_str());
        return 1;
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::perror("xsessiond: bind");
        return 1;
    }
    // World-connectable: any local user may authenticate *as themselves*; PAM is
    // the gate. Peer-credential authorization (per-session ownership) arrives
    // with the session opcodes in a later phase — see design §8.
    ::chmod(path.c_str(), 0666);

    if (::listen(lfd, 16) != 0) { std::perror("xsessiond: listen"); return 1; }

    // fd → per-connection Session. unordered_map keeps element *addresses* stable
    // across insert/rehash, which matters: session_authenticate() stashes
    // &Session as PAM's conv appdata, so the node must not move under it.
    std::unordered_map<int, Session> sessions;
    g_sessions = &sessions;   // the libseat activation callbacks push to it

    // Phase 2b: become a libseat client of real seatd (opt-in). The initial
    // enable_seat callback fires during the priming dispatch loop and flips
    // g_libseat_active. Fatal if requested but unavailable — the operator asked
    // for the brokered-master path explicitly.
    if (want_libseat) {
        g_libseat = ::libseat_open_seat(&g_libseat_listener, nullptr);
        if (!g_libseat) { std::perror("xsessiond: libseat_open_seat"); return 1; }
        for (int i = 0; i < 100 && !g_libseat_active; ++i) {
            if (::libseat_dispatch(g_libseat, 20) < 0) {
                std::perror("xsessiond: libseat_dispatch (priming)");
                return 1;
            }
        }
        if (!g_libseat_active) {
            std::fprintf(stderr, "xsessiond: seat never activated\n");
            return 1;
        }
        std::fprintf(stderr, "xsessiond: libseat-client mode active (seat brokered)\n");
    }

    // Close a connection: PAM/session teardown (utmpx logout, close leased
    // devices), drop from the map, close the fd.
    auto drop = [&](int fd) {
        if (auto it = sessions.find(fd); it != sessions.end()) {
            session_teardown(it->second);          // devices closed first...
            sessions.erase(it);
        }
        g_seat.onDisconnect(fd);                   // ...then the console back
        ::close(fd);
    };

    // Layout of pfds each pass: [0] = listen fd; [1] = the VT-signal pipe;
    // [2] = libseat fd (only in libseat mode); then one entry per connection.
    // first_conn marks where the connection entries start so the serve loop
    // never treats one of those as a connection (dropping the seat fd would
    // close libseat's socket).
    const int  seat_fd    = g_libseat ? ::libseat_get_fd(g_libseat) : -1;
    const size_t first_conn = (seat_fd >= 0) ? 3 : 2;

    std::vector<struct pollfd> pfds;
    for (;;) {
        pfds.clear();
        pfds.push_back(pollfd{ lfd, POLLIN, 0 });
        pfds.push_back(pollfd{ g_sig_pipe[0], POLLIN, 0 });
        if (seat_fd >= 0) pfds.push_back(pollfd{ seat_fd, POLLIN, 0 });
        for (const auto& [cfd, s] : sessions) pfds.push_back(pollfd{ cfd, POLLIN, 0 });

        // Sleep until something happens — or until a switch away that's
        // waiting for the compositor's DisableAck runs out of patience.
        if (::poll(pfds.data(), pfds.size(), g_seat.pollTimeoutMs(now_ms())) < 0) {
            if (errno == EINTR) continue;
            std::perror("xsessiond: poll");
            continue;
        }

        // VT switch signals, in the order they came.
        bool stopping = false;
        if (pfds[1].revents & POLLIN) {
            char sig[16];
            ssize_t k;
            while ((k = ::read(g_sig_pipe[0], sig, sizeof(sig))) > 0)
                for (ssize_t j = 0; j < k; ++j) {
                    if (sig[j] == 'R')      g_seat.onReleaseRequest(now_ms());
                    else if (sig[j] == 'A') g_seat.onAcquire();
                    else                    stopping = true;
                }
        }
        if (stopping) {
            // End every session (PAM, utmpx logout, our device copies — the
            // compositor keeps its own), then give the console back. A running
            // compositor notices the closed socket and grabs the keyboard itself.
            std::fprintf(stderr, "xsessiond: stopping\n");
            for (auto& [cfd, s] : sessions) { session_teardown(s); ::close(cfd); }
            sessions.clear();
            g_seat.shutdown();
            ::unlink(path.c_str());
            return 0;
        }
        g_seat.onTick(now_ms());

        // Pump seatd first: libseat_dispatch runs the enable/disable callbacks,
        // which may push activation to the connections we serve below.
        if (seat_fd >= 0 && (pfds[2].revents & POLLIN)) {
            if (::libseat_dispatch(g_libseat, 0) < 0)
                std::perror("xsessiond: libseat_dispatch");
        }

        // Accept new connections first.
        if (pfds[0].revents & POLLIN) {
            int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd >= 0) {
                Session fresh{};                    // fresh per-connection state
                fresh.peer_ok = peer_allowed(cfd);
                if (!fresh.peer_ok)
                    std::fprintf(stderr, "xsessiond: refusing a client that isn't the compositor (%s)\n",
                                 fbx::xserver::peer::executable(cfd).c_str());
                sessions.emplace(cfd, std::move(fresh));
            } else if (errno != EINTR) {
                std::perror("xsessiond: accept");
            }
        }

        // Serve existing connections. Iterate the pfds snapshot (not the map),
        // so a drop() mid-pass is safe; indices below first_conn are the listen
        // (and, in libseat mode, seat) fds handled above. A connection accepted
        // this pass isn't in the snapshot — it waits for the next poll, fine.
        for (size_t i = first_conn; i < pfds.size(); ++i) {
            const short re = pfds[i].revents;
            if (re == 0) continue;
            const int cfd = pfds[i].fd;
            if (re & (POLLERR | POLLHUP | POLLNVAL)) { drop(cfd); continue; }
            if (!(re & POLLIN)) continue;

            auto it = sessions.find(cfd);
            if (it == sessions.end()) continue;     // already dropped this pass

            unsigned char buf[kMaxMessage];
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0 ||
                !dispatch_datagram(cfd, it->second, buf, static_cast<size_t>(n))) {
                drop(cfd);                          // EOF / error / bad framing
            }
        }
    }
}
