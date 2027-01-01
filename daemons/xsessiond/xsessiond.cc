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
#include "xserver/xsessiond_desktop.h"
#include "xserver/console_screen.h"
#include "xserver/priv_ops.h"
#include "xserver/firewall.h"
#include <sys/param.h>
#include <sys/module.h>
#include "xserver/system_mark.h"
#include "xserver/adblock_apply.h"
#include "xserver/peer_identity.h"
#include "xserver/pin.h"
#include "xserver/disk_password.h"
#include "xserver/disk_ops.h"
#include "xserver/usb_eject.h"
#include "xserver/usb_media.h"
#include "xserver/vpn_conf.h"
#include "xserver/modem_info.h"
#include "xserver/modem_ops.h"
#include "xserver/wifi_saved.h"
#include "xserver/account_ops.h"
#include "xserver/early_log.h"
#include "xserver/share_listener.h"
#include "xserver/smb/ntlm.h"

#include <filesystem>
#include <security/pam_appl.h>
#include <sys/consio.h>
#include <sys/ioccom.h>
#include <sys/kbio.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <dev/evdev/input.h>
#include <termios.h>
#include <ttyent.h>
#include <time.h>
#include <sys/wait.h>
#include <spawn.h>
#include <sys/socket.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/sockio.h>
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
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <iterator>
#include <login_cap.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <poll.h>
#include <pwd.h>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utmpx.h>
#include <vector>

extern char** environ;

namespace {

using namespace fbx::xserver::xsessiond;
using fbx::xserver::ConsoleScreen;
using fbx::xserver::parseConsoleScreens;

// Device-node allowlist (phase 2a). A brokered OpenDevice may only hand out fds
// for real seat devices, never arbitrary files — the path is realpath()'d and
// must sit under one of these prefixes. Defaults to the DRM + evdev dirs; a
// test/dev override (XSESSIOND_DEV_PREFIX, read before env scrub) replaces them
// and relaxes the char-device requirement so the fd-passing path can be
// exercised headlessly against a scratch file. Set once in main().
std::vector<std::string> g_dev_prefixes;
bool g_dev_strict = true;   // require S_ISCHR on opened nodes (off in test mode)

// Setuid/daemon hygiene: never trust an inherited environment (PATH, IFS, LD_*,
// locale) — PAM and libc may consult it. Rebuild a minimal, fixed one.
void scrub_environment() {
    static char* empty[] = {nullptr};
    environ = empty;
    setenv("PATH", "/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/bin", 1);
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
    char          ut_line[8] = "xsess0";   // (each desktop its own: xsess0, xsess1, …)
    pid_t         leader = 0;
    // Devices leased to this connection (id → daemon-side fd). Closed on
    // CloseDevice or connection teardown. The peer holds its own SCM_RIGHTS copy.
    std::map<int,int> devices;
    // What each leased device is (native seat: DRM loses master and input is
    // revoked while switched away). Same keys as devices.
    std::map<int,char> kinds;          // 'd' DRM, 'i' input, '?' other
    int           next_dev = 1;
};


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
    std::strncpy(u.ut_line, s.ut_line, sizeof(u.ut_line) - 1);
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
    std::strncpy(u.ut_line, s.ut_line, sizeof(u.ut_line) - 1);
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

// update.check / update.install / shares.install run freebsdx-update beside the daemon, which goes on
// serving the seat: pkg can take minutes. It leaves what happened in
// /var/run/freebsdx-update. One at a time.
std::string g_update_helper = "/usr/local/libexec/freebsdx-update";
bool        g_update_helper_strict = true;   // root's own file (tests use another)
pid_t       g_update_pid = -1;

bool updateRunning() {
    if (g_update_pid <= 0) return false;
    int status = 0;
    const pid_t r = ::waitpid(g_update_pid, &status, WNOHANG);
    if (r == 0 || (r < 0 && errno == EINTR)) return true;
    g_update_pid = -1;
    return false;
}

int32_t startUpdate(const char* what) {
    if (updateRunning()) return -EBUSY;
    struct stat st{};
    if (::lstat(g_update_helper.c_str(), &st) != 0) return -errno;
    if (!S_ISREG(st.st_mode) || (g_update_helper_strict && (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH)))))
        return -EPERM;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    // A group of its own, with signals as usual: stopping the daemon doesn't stop pkg
    // halfway through.
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t def;
    sigfillset(&def);
    posix_spawnattr_setsigdefault(&at, &def);
    posix_spawnattr_setpgroup(&at, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
    char* const argv[] = {const_cast<char*>(g_update_helper.c_str()), const_cast<char*>(what), nullptr};
    char* const env[] = {const_cast<char*>("PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin"),
                         const_cast<char*>("HOME=/root"), const_cast<char*>("LC_ALL=C"), nullptr};
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, g_update_helper.c_str(), &fa, &at, argv, env);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rc != 0) return -rc;
    g_update_pid = pid;
    return 0;
}

// A root program that works beside the daemon on the one kind of system it's for: the
// installer's on the live stick, Recovery's on the recovery partition. What it's asked goes
// to its input (never argv: a password or its hash may be in it); how it goes is in `status`.
struct RootHelper {
    std::string path, status;
    const char* mark;               // the file that says this is that kind of system
    bool        test = false;       // (a made-up helper, and no such system)
    pid_t       pid = -1;

    bool running() {
        if (pid <= 0) return false;
        int st = 0;
        const pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR)) return true;
        pid = -1;
        return false;
    }
    int32_t spawn(const char* what, const std::string& input, pid_t& out) const {
        struct stat st{};
        if (!test && ::stat(mark, &st) != 0) return -EPERM;
        if (::lstat(path.c_str(), &st) != 0) return -errno;
        if (!S_ISREG(st.st_mode) || (!test && (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))))) return -EPERM;
        int in[2];
        if (::pipe2(in, O_CLOEXEC) != 0) return -errno;
        // (At most kMaxField of it: a pipe holds that without a reader.)
        const bool written = ::write(in[1], input.data(), input.size()) == static_cast<ssize_t>(input.size());
        ::close(in[1]);
        if (!written) { ::close(in[0]); return -EIO; }
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);
        posix_spawnattr_t at;
        posix_spawnattr_init(&at);
        sigset_t def;
        sigfillset(&def);
        posix_spawnattr_setsigdefault(&at, &def);
        posix_spawnattr_setpgroup(&at, 0);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
        char* const argv[] = {const_cast<char*>(path.c_str()), const_cast<char*>(what), nullptr};
        char* const env[] = {const_cast<char*>("PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin"),
                             const_cast<char*>("HOME=/root"), const_cast<char*>("LC_ALL=C"), nullptr};
        const int rc = ::posix_spawn(&out, path.c_str(), &fa, &at, argv, env);
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);
        ::close(in[0]);
        return rc != 0 ? -rc : 0;
    }
    int32_t start(const std::string& input) {
        if (running()) return -EBUSY;
        (void)::unlink(status.c_str());      // how the last one went isn't how this one goes
        pid_t p = -1;
        const int32_t rc = spawn("run", input, p);
        if (rc == 0) pid = p;
        return rc;
    }
    // It lets go of the disk itself, then says it was cancelled.
    int32_t cancel() {
        if (!running()) return -ESRCH;
        return ::kill(pid, SIGTERM) == 0 ? 0 : -errno;
    }
    // One question, waited for (in runBeside's process): its exit status, or -errno.
    int32_t ask(const char* what, const std::string& input) const {
        pid_t p = -1;
        if (const int32_t rc = spawn(what, input, p); rc != 0) return rc;
        int st = 0;
        while (::waitpid(p, &st, 0) < 0)
            if (errno != EINTR) return -errno;
        return WIFEXITED(st) ? WEXITSTATUS(st) : -EIO;
    }
};
RootHelper g_install{"/usr/local/libexec/xinstalld", "/var/run/freebsdx-install", "/etc/freebsdx-live"};
RootHelper g_recovery{"/usr/local/libexec/xrecoverd", "/var/run/freebsdx-recovery", "/etc/freebsdx-recovery"};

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

// What a FIXED command prints (no shell), at most 256 KB; its errors go nowhere.
std::string captureFixed(const char* path, std::vector<const char*> argv) {
    argv.push_back(nullptr);
    int p[2] = {-1, -1};
    if (::pipe2(p, O_CLOEXEC) != 0) return {};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    const int rc = ::posix_spawn(&pid, path, &fa, nullptr, const_cast<char* const*>(argv.data()), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(p[1]);
    std::string out;
    if (rc == 0) {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(p[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0 || out.size() > (256u << 10)) break;
            out.append(buf, static_cast<size_t>(n));
        }
    }
    ::close(p[0]);
    if (rc == 0) { int status = 0; while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {} }
    return out;
}

// usb.eject: unmount what is on one USB drive and switch the drive off, so it can
// be pulled out. The rules are in usb_eject.h. Runs in a process of its own
// (runBeside): writing what is left to a slow drive can take a while.
int32_t ejectUsb(const std::string& arg, uid_t caller_uid) {
    using namespace fbx::xserver;
    uint32_t bus = 0, addr = 0;
    if (!usbeject::parseAddress(arg, bus, addr)) return -EINVAL;

    std::vector<std::string> disks;
    const std::string devlist = captureFixed("/sbin/camcontrol", {"camcontrol", "devlist", "-v"});
    for (uint32_t unit = 0; unit < 64; ++unit) {
        char location[512] = {};
        size_t len = sizeof(location) - 1;
        if (::sysctlbyname(("dev.umass." + std::to_string(unit) + ".%location").c_str(), location, &len, nullptr, 0) != 0)
            continue;
        if (!usbeject::locationIs(location, bus, addr)) continue;
        for (auto& d : usbeject::disksOn(devlist, unit)) disks.push_back(std::move(d));
    }
    if (disks.empty()) return -ENODEV;   // not a USB drive

    // Everything on those disks a filesystem could be mounted from.
    size_t len = 0;
    std::string conf;
    if (::sysctlbyname("kern.geom.conftxt", nullptr, &len, nullptr, 0) == 0) {
        conf.resize(len + 4096);
        len = conf.size();
        if (::sysctlbyname("kern.geom.conftxt", conf.data(), &len, nullptr, 0) != 0) return -errno;
        conf.resize(len);
    }
    std::set<std::string> from;
    for (const auto& d : disks)
        for (const auto& p : usbeject::providersOf(conf, d)) from.insert("/dev/" + p);

    int n = ::getfsstat(nullptr, 0, MNT_WAIT);
    if (n < 0) return -errno;
    std::vector<struct statfs> mounts(static_cast<size_t>(n) + 16);
    n = ::getfsstat(mounts.data(), static_cast<long>(mounts.size() * sizeof(struct statfs)), MNT_WAIT);
    if (n < 0) return -errno;
    mounts.resize(static_cast<size_t>(n));
    std::erase_if(mounts, [&](const struct statfs& m) { return from.count(m.f_mntfromname) == 0; });
    // All of them or none: nothing is unmounted if one may not be.
    for (const auto& m : mounts)
        if (!usbeject::mayUnmount(m.f_mntonname, m.f_owner, caller_uid)) return -EPERM;
    for (auto m = mounts.rbegin(); m != mounts.rend(); ++m) {   // the last mounted first
        if (::unmount(m->f_mntonname, 0) != 0) return -errno;
        if (usbeject::ownFolder(m->f_mntonname, m->f_mntfromname)) ::rmdir(m->f_mntonname);   // (only if it's empty)
    }

    for (const auto& d : disks) {
        if (d.compare(0, 2, "cd") == 0) continue;   // (geom has it open only while mounted)
        if (!usbeject::idleMode(captureFixed("/sbin/geom", {"geom", "disk", "list", d.c_str()}))) return -EBUSY;
    }
    for (const auto& d : disks)   // parks it; a stick that doesn't know how says no, and that's fine
        (void)captureFixed("/sbin/camcontrol", {"camcontrol", d.compare(0, 2, "cd") == 0 ? "eject" : "stop", d.c_str()});
    const std::string ugen = "ugen" + std::to_string(bus) + "." + std::to_string(addr);
    return runFixed("/usr/sbin/usbconfig", {"usbconfig", "-d", ugen.c_str(), "power_off"}) == 0 ? 0 : -EIO;
}

// Answers `serial` on `fd` from a process of its own, for a request that may take
// long: the daemon goes on serving the seat (a console switch can't wait for a USB
// drive). One at a time.
pid_t g_beside_pid = -1;
// The person who asked for what runs beside, and whether their own password was found right
// there (pin.h's gate is this process's, so the one beside says so by how it ends).
std::string g_beside_login;
std::string g_beside_next;               // (the caller's, taken by runBeside as it starts one)
std::string g_password_right_for;
constexpr int kBesidePasswordGiven = 42;
void besideEnded(int status);

void runBeside(int fd, uint32_t serial, const std::function<int32_t()>& work) {
    int status = 0;
    // The last one answers just before it ends: one asked for right after that isn't early.
    for (int i = 0; g_beside_pid > 0 && i < 20; ++i) {
        if (::waitpid(g_beside_pid, &status, WNOHANG) != 0) { besideEnded(status); break; }
        ::usleep(5000);
    }
    if (g_beside_pid > 0) {
        g_beside_next.clear();
        send_reply(fd, serial, Reply::PrivilegedResult, -EAGAIN);
        return;
    }
    g_beside_login = std::move(g_beside_next);
    g_beside_next.clear();
    const pid_t pid = ::fork();
    if (pid < 0) {
        g_beside_login.clear();
        send_reply(fd, serial, Reply::PrivilegedResult, -errno);
        return;
    }
    if (pid > 0) { g_beside_pid = pid; return; }
    g_password_right_for.clear();
    // Only this client's socket is kept: the seat's devices and the other clients
    // are the daemon's. Signals as in any program.
    for (int s : {SIGUSR1, SIGUSR2, SIGIO, SIGTERM, SIGINT, SIGHUP}) ::signal(s, SIG_DFL);
    if (fd != 3) ::dup2(fd, 3);
    (void)::fcntl(3, F_SETFD, FD_CLOEXEC);   // (not for what's run here: a service started would keep it)
    ::closefrom(4);
    send_reply(3, serial, Reply::PrivilegedResult, work());
    ::_exit(!g_beside_login.empty() && g_password_right_for == g_beside_login ? kBesidePasswordGiven : 0);
}

// wifi.forget / wifi.autoconnect: one network's entry in the system's own list.
std::string g_wifi_conf = "/etc/wpa_supplicant.conf";

// `edit` turns the file's text into what it should be, or says why not.
int32_t rewriteWifiConf(const std::function<int32_t(const std::string& text, std::string& now)>& edit) {
    const int fd = ::open(g_wifi_conf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct stat st{};
    std::string text;
    int32_t err = 0;
    if (::fstat(fd, &st) != 0) err = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_size > (1 << 20)) err = -EINVAL;
    else {
        text.resize(static_cast<size_t>(st.st_size));
        if (::pread(fd, text.data(), text.size(), 0) != static_cast<ssize_t>(text.size())) err = -EIO;
    }
    ::close(fd);
    if (err) return err;
    std::string now;
    if ((err = edit(text, now)) != 0) return err;
    if (now == text) return 0;
    // Beside it and then in its place: never a half-written list. It holds the
    // networks' passwords, so it's root's alone from the start, then as it was.
    const std::string tmp = g_wifi_conf + ".freebsdx";
    ::unlink(tmp.c_str());
    const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) return -errno;
    if (::write(out, now.data(), now.size()) != static_cast<ssize_t>(now.size())) err = -EIO;
    else if (::fchown(out, st.st_uid, st.st_gid) != 0 || ::fchmod(out, st.st_mode & 07777) != 0 || ::fsync(out) != 0) err = -errno;
    ::close(out);
    if (!err && ::rename(tmp.c_str(), g_wifi_conf.c_str()) != 0) err = -errno;
    if (err) ::unlink(tmp.c_str());
    return err;
}

int32_t editSavedWifi(const std::string& ssid, fbx::xserver::wifi::SavedEdit edit) {
    return rewriteWifiConf([&](const std::string& text, std::string& now) {
        bool found = false;
        now = fbx::xserver::wifi::editSaved(text, ssid, edit, found);
        return found ? 0 : -ENOENT;
    });
}

// wifi.save: "<name in hex>:<key>", so it's joined again after a restart.
int32_t saveWifi(std::string_view arg) {
    return rewriteWifiConf([&](const std::string& text, std::string& now) {
        using fbx::xserver::wifi::Saved;
        const size_t colon = arg.find(':');
        Saved result{};
        now = fbx::xserver::wifi::saveNetwork(text, arg.substr(0, colon), arg.substr(colon + 1), result);
        return result == Saved::Ok ? 0 : result == Saved::Protected ? -EEXIST : -EFTYPE;
    });
}

// power.off / power.restart: the system's own orderly way down (services stopped,
// programs asked to end, disks written), which shutdown starts and then returns.
std::string g_shutdown = "/sbin/shutdown";
std::string g_service = "/usr/sbin/service";

int32_t shutDown(const char* how) {
    if (updateRunning() || g_install.running() || g_recovery.running()) return -EBUSY;   // never halfway through replacing the system's files
    return runFixed(g_shutdown.c_str(), {"shutdown", how, "now"}) == 0 ? 0 : -EIO;
}

// Recovery, once: a word for the boot menu in place of its count of starts (packaging's
// recovery/local.lua, which puts the count back as it goes there).
int32_t restartToRecovery() {
    if (!fbx::xserver::hasRecovery()) return -ENOENT;
    const auto next = [](const char* v) {
        return runFixed("/sbin/zfsbootcfg", {"zfsbootcfg", "-n", "freebsd:nvstore", "-k", "freebsdx_starts", "-v", v}) == 0;
    };
    if (!next("recovery")) return -EIO;
    const int32_t rc = shutDown("-r");
    if (rc != 0) (void)next("0");       // (not now: nor at some later start)
    return rc;
}

// ── disk.mount / disk.unmount / disk.format (rules: disk_ops.h) ──
// Each runs in a process of its own (runBeside): a disk can be slow.

struct DiskNow {
    fbx::xserver::diskops::Place place;
    std::map<std::string, bool> modes;
    std::vector<fbx::xserver::diskops::Mounted> mounts;
};

int32_t lookAt(const std::string& dev, DiskNow& now, bool whole = false) {
    using namespace fbx::xserver;
    size_t len = 0;
    std::string conf;
    if (::sysctlbyname("kern.geom.conftxt", nullptr, &len, nullptr, 0) != 0) return -errno;
    conf.resize(len + 4096);
    len = conf.size();
    if (::sysctlbyname("kern.geom.conftxt", conf.data(), &len, nullptr, 0) != 0) return -errno;
    conf.resize(len);
    now.place = whole ? diskops::locateDisk(conf, dev) : diskops::locate(conf, dev);
    if (now.place.disk.empty()) return -ENODEV;

    now.modes = diskops::idle(captureFixed("/sbin/geom", {"geom", "disk", "list", now.place.disk.c_str()}));
    for (const auto& table : now.place.tables)
        for (const auto& [name, quiet] : diskops::idle(captureFixed("/sbin/geom", {"geom", "part", "list", table.c_str()}))) {
            auto [it, fresh] = now.modes.try_emplace(name, quiet);
            if (!fresh) it->second = it->second && quiet;
        }

    int n = ::getfsstat(nullptr, 0, MNT_WAIT);
    if (n < 0) return -errno;
    std::vector<struct statfs> all(static_cast<size_t>(n) + 16);
    n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_WAIT);
    if (n < 0) return -errno;
    all.resize(static_cast<size_t>(n));
    for (const auto& m : all) {
        const std::string_view from = m.f_mntfromname;
        if (from.substr(0, 5) == "/dev/") now.mounts.push_back({std::string(from.substr(5)), m.f_mntonname, m.f_owner});
    }
    return 0;
}

int32_t refusal(fbx::xserver::diskops::May may) {
    using fbx::xserver::diskops::May;
    switch (may) {
    case May::Yes:             return 0;
    case May::NoSuchPartition: return -ENODEV;
    case May::InUse:           return -EBUSY;
    case May::SystemDisk:      break;
    }
    return -EPERM;
}
int32_t mayUse(const DiskNow& now, const std::string& dev, uid_t caller_uid) {
    return refusal(fbx::xserver::diskops::mayUse(now.place, dev, now.modes, now.mounts, caller_uid));
}

// Is there an XTFS volume on it?
bool isXtfs(const std::string& node) {
    const int fd = ::open(node.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool found = false;
    std::vector<char> block(4096);               // (a disk is read by whole sectors)
    for (const size_t at : fbx::xserver::diskops::kXtfsAt)
        found = found || (::pread(fd, block.data(), block.size(), static_cast<off_t>(at)) == static_cast<ssize_t>(block.size()) &&
                          fbx::xserver::diskops::xtfsSuper({block.data(), block.size()}));
    ::close(fd);
    return found;
}

constexpr const char* kNewfsXtfs = "/usr/local/sbin/newfs_xtfs";

std::string typeOf(const std::string& node) {
    std::string type = captureFixed("/usr/sbin/fstyp", {"fstyp", node.c_str()});
    while (!type.empty() && (type.back() == '\n' || type.back() == ' ')) type.pop_back();
    return type;
}

// disk.name: what a partition is formatted as, and what an XTFS volume is called. GEOM knows
// other file systems' names and not this one's, and only root reads a disk. Nothing on it is
// changed.
void forgetName(const std::string& dev) {
    const std::string at = std::string(fbx::xserver::diskops::kNamesFolder) + "/" + dev;
    ::unlink(at.c_str());
    ::unlink((at + fbx::xserver::diskops::kTypeEnding).c_str());
}
// A line left there for anyone to read.
int32_t leaveWord(const std::string& name, const std::string& text) {
    using fbx::xserver::diskops::kNamesFolder;
    if (::mkdir(kNamesFolder, 0755) != 0 && errno != EEXIST) return -errno;
    const std::string at = std::string(kNamesFolder) + "/" + name, fresh = at + ".new";   // (/var/run is root's, and so is this)
    const int out = ::open(fresh.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (out < 0) return -errno;
    const bool ok = ::write(out, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && ::fchmod(out, 0644) == 0;
    ::close(out);
    if (!ok || ::rename(fresh.c_str(), at.c_str()) != 0) { ::unlink(fresh.c_str()); return -EIO; }
    return 0;
}
int32_t readName(const std::string& dev) {
    using namespace fbx::xserver::diskops;
    forgetName(dev);                             // (another stick's, there before)
    const std::string node = "/dev/" + dev;
    const int fd = ::open(node.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    std::string head(4096, '\0'), super[2];
    if (::pread(fd, head.data(), 4096, 0) != 4096) head.clear();
    for (size_t i = 0; i < 2; ++i) {
        super[i].resize(4096);
        if (::pread(fd, super[i].data(), 4096, static_cast<off_t>(kXtfsAt[i])) != 4096) super[i].clear();
    }
    ::close(fd);
    const std::string type = formattedAs(typeOf(node), head, xtfsSuper(super[0]) || xtfsSuper(super[1]));
    if (!type.empty())
        if (const int32_t r = leaveWord(dev + kTypeEnding, type); r != 0) return r;
    const std::string name = type == "xtfs" ? xtfsName(super[0], super[1]) : std::string{};
    if (name.empty()) return 0;
    const int32_t r = leaveWord(dev, name);
    return r == 0 ? 1 : r;
}
int32_t nameDisk(const std::string& dev, uid_t caller_uid) {
    DiskNow now;
    if (const int32_t r = lookAt(dev, now); r != 0) return r;
    // Open is no matter where that's the stick's own mount, by the person asking. In use without
    // one, it's the system's: a ZFS partition, swap.
    const int32_t r = mayUse(now, dev, caller_uid);
    const bool open = r == -EBUSY && std::ranges::any_of(now.mounts, [&](const auto& m) {
        return std::ranges::find(now.place.names, m.from) != now.place.names.end(); });
    return r == 0 || open ? readName(dev) : r;
}

int32_t mountDisk(const std::string& dev, uid_t caller_uid) {
    DiskNow now;
    if (const int32_t r = lookAt(dev, now); r != 0) return r;
    // Mounted for the person asking, so there has to be one.
    const passwd* pw = caller_uid == 0 || caller_uid == static_cast<uid_t>(-1) ? nullptr : ::getpwuid(caller_uid);
    if (!pw) return -EPERM;
    const gid_t gid = pw->pw_gid;
    if (const int32_t r = mayUse(now, dev, caller_uid); r != 0) return r;

    const std::string node = "/dev/" + dev;
    std::string type = typeOf(node);
    if (type.empty() && isXtfs(node)) type = "xtfs";
    if (type != "xtfs" && type != "msdosfs" && type != "ufs" && type != "cd9660" && type != "ext2fs") return -EFTYPE;

    // /media is root's, so nobody else can put anything in the way there.
    const std::string where = "/media/" + dev;
    if (::mkdir("/media", 0755) != 0 && errno != EEXIST) return -errno;
    if (::mkdir(where.c_str(), 0755) != 0) {
        struct stat st{};
        if (errno != EEXIST) return -errno;
        if (::lstat(where.c_str(), &st) != 0) return -errno;
        if (!S_ISDIR(st.st_mode)) return -ENOTDIR;
    }
    int rc = -1;
    // Never with programs that would run as someone else (nosuid).
    if (type == "msdosfs") {   // it has no owners: the person asking gets it
        const std::string u = std::to_string(caller_uid), g = std::to_string(gid);
        rc = runFixed("/sbin/mount_msdosfs", {"mount_msdosfs", "-o", "nosuid", "-L", "C.UTF-8", "-u", u.c_str(), "-g", g.c_str(),
                                              "-m", "0644", "-M", "0755", node.c_str(), where.c_str()});
        if (rc != 0)           // without the name conversion's kernel module
            rc = runFixed("/sbin/mount_msdosfs", {"mount_msdosfs", "-o", "nosuid", "-u", u.c_str(), "-g", g.c_str(),
                                                  "-m", "0644", "-M", "0755", node.c_str(), where.c_str()});
    } else if (type == "xtfs") {   // everything on it is the person's who asks: it goes from one computer to another
        const std::string how = "nosuid,uid=" + std::to_string(caller_uid) + ",gid=" + std::to_string(gid);
        rc = runFixed("/sbin/mount", {"mount", "-t", "xtfs", "-o", how.c_str(), node.c_str(), where.c_str()});
        struct xvfsconf known{};   // (the kernel loads xtfs.ko by itself, where there is one for it)
        if (rc != 0 && ::getvfsbyname("xtfs", &known) != 0) { ::rmdir(where.c_str()); return -EOPNOTSUPP; }
    } else {
        if (type == "ufs") (void)runFixed("/sbin/fsck_ffs", {"fsck_ffs", "-p", node.c_str()});   // pulled out last time
        rc = runFixed("/sbin/mount", {"mount", "-t", type.c_str(), "-o", type == "cd9660" ? "nosuid,ro" : "nosuid",
                                      node.c_str(), where.c_str()});
    }
    if (rc != 0) { ::rmdir(where.c_str()); return -EIO; }
    if (type == "ufs") {
        // A new one is root's, so nothing could be put on it: an empty one is theirs.
        bool empty = true;
        struct stat st{};
        if (DIR* d = ::opendir(where.c_str())) {
            while (const dirent* e = ::readdir(d)) {
                const std::string_view n = e->d_name;
                empty = empty && (n == "." || n == ".." || n == ".snap");
            }
            if (empty && ::fstat(::dirfd(d), &st) == 0 && st.st_uid == 0) (void)::fchown(::dirfd(d), caller_uid, gid);
            ::closedir(d);
        }
    }
    return 0;
}

int32_t unmountDisk(const std::string& dev, uid_t caller_uid) {
    DiskNow now;
    if (const int32_t r = lookAt(dev, now); r != 0) return r;
    std::vector<std::string> places;
    for (const auto& m : now.mounts) {
        if (std::find(now.place.names.begin(), now.place.names.end(), m.from) == now.place.names.end()) continue;
        if (!fbx::xserver::usbeject::mayUnmount(m.on, m.by, caller_uid)) return -EPERM;
        places.push_back(m.on);
    }
    if (places.empty()) return -ENOENT;
    for (auto p = places.rbegin(); p != places.rend(); ++p)
        if (::unmount(p->c_str(), 0) != 0) return -errno;      // never by force
    ::rmdir(("/media/" + dev).c_str());                        // (ours, and only if it's empty)
    return 0;
}

// Whether what makes it is there, and for whom: asked before anything is erased.
int32_t canMake(const std::string& fs, uid_t caller_uid) {
    if (fs != "xtfs") return 0;
    if (::access(kNewfsXtfs, X_OK) != 0) return -EOPNOTSUPP;
    return caller_uid == 0 || caller_uid == static_cast<uid_t>(-1) || !::getpwuid(caller_uid) ? -EPERM : 0;
}
// Makes a filesystem on what may be used for it, as was found out before.
int32_t makeFs(const fbx::xserver::diskops::Format& f, uid_t caller_uid) {
    using namespace fbx::xserver;
    if (const int32_t r = canMake(f.fs, caller_uid); r != 0) return r;
    const std::string node = "/dev/" + f.dev;
    std::vector<const char*> argv;
    const char* program = f.fs == "ufs" ? "/sbin/newfs" : f.fs == "xtfs" ? kNewfsXtfs : "/sbin/newfs_msdos";
    std::string owner, group, cluster;
    if (f.fs == "ufs") argv = {"newfs", "-U"};
    else if (f.fs == "xtfs") {   // -f: over what's there, as was asked. It's the person's who asks
        const passwd* pw = ::getpwuid(caller_uid);
        if (!pw) return -EPERM;
        owner = std::to_string(caller_uid);
        group = std::to_string(pw->pw_gid);
        argv = {"newfs_xtfs", "-f", "-u", owner.c_str(), "-g", group.c_str()};
    } else {
        argv = {"newfs_msdos", "-F", "32"};
        off_t bytes = 0;
        u_int sector = 0;
        const int fd = ::open(node.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0 && ::ioctl(fd, DIOCGMEDIASIZE, &bytes) == 0 && ::ioctl(fd, DIOCGSECTORSIZE, &sector) == 0)
            if (const uint32_t c = diskops::fat32Cluster(static_cast<uint64_t>(bytes), sector); c != 0) {
                cluster = std::to_string(c);
                argv.push_back("-b");
                argv.push_back(cluster.c_str());
            }
        if (fd >= 0) ::close(fd);
    }
    if (!f.label.empty()) { argv.push_back("-L"); argv.push_back(f.label.c_str()); }
    argv.push_back(node.c_str());
    forgetName(f.dev);
    if (runFixed(program, argv) != 0) return -EIO;
    (void)readName(f.dev);
    return 0;
}
int32_t formatDisk(const std::string& arg, uid_t caller_uid) {
    using namespace fbx::xserver;
    diskops::Format f;
    if (!diskops::parseFormat(arg, f)) return -EINVAL;
    DiskNow now;
    if (const int32_t r = lookAt(f.dev, now); r != 0) return r;
    if (const int32_t r = mayUse(now, f.dev, caller_uid); r != 0) return r;
    return makeFs(f, caller_uid);
}

// disk.erase: whatever partitions a disk has go, and one that fills it is made and formatted.
int32_t eraseDisk(const std::string& arg, uid_t caller_uid) {
    using namespace fbx::xserver;
    diskops::Format f;
    if (!diskops::parseFormat(arg, f)) return -EINVAL;
    DiskNow now;
    if (const int32_t r = lookAt(f.dev, now, true); r != 0) return r;
    if (const int32_t r = refusal(diskops::mayErase(now.place, now.modes, now.mounts, caller_uid)); r != 0) return r;
    if (const int32_t r = canMake(f.fs, caller_uid); r != 0) return r;

    const std::string disk = f.dev, node = "/dev/" + disk;
    off_t bytes = 0;
    u_int sector = 0;
    {   // (a card whose lock is on says so here, with nothing changed yet)
        const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) return -errno;
        const bool known = ::ioctl(fd, DIOCGMEDIASIZE, &bytes) == 0 && ::ioctl(fd, DIOCGSECTORSIZE, &sector) == 0;
        ::close(fd);
        if (!known || sector == 0) return -EIO;
    }
    constexpr off_t kEnds = 1024 * 1024;
    if (bytes < 8 * kEnds) return -ENOSPC;
    for (const auto& name : now.place.names) if (diskops::deviceName(name)) forgetName(name);
    if (!now.place.tables.empty() && runFixed("/sbin/gpart", {"gpart", "destroy", "-F", disk.c_str()}) != 0) return -EIO;
    {   // What an earlier table or filesystem left where the new ones look: both ends.
        const int fd = ::open(node.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -errno;
        const std::vector<char> none(static_cast<size_t>(kEnds), 0);
        const off_t last = (bytes / kEnds - 1) * kEnds;
        bool ok = true;
        for (const off_t at : {off_t{0}, kEnds, last, last + kEnds}) {
            const size_t n = static_cast<size_t>(std::min<off_t>(kEnds, bytes - at));
            ok = ok && (n == 0 || ::pwrite(fd, none.data(), n, at) == static_cast<ssize_t>(n));
        }
        ::close(fd);
        if (!ok) return -EIO;
    }
    const auto how = diskops::divide(f.fs, static_cast<uint64_t>(bytes), sector);
    if (runFixed("/sbin/gpart", {"gpart", "create", "-s", how.scheme, disk.c_str()}) != 0 ||
        runFixed("/sbin/gpart", {"gpart", "add", "-a", "1m", "-i", "1", "-t", how.type, disk.c_str()}) != 0) return -EIO;
    f.dev = disk + how.ending;
    for (int i = 0; ::access(("/dev/" + f.dev).c_str(), F_OK) != 0; ++i) {   // (its node comes a moment later)
        if (i == 50) return -EIO;
        ::usleep(100'000);
    }
    return makeFs(f, caller_uid);
}

// ── media.grant (usb_media.h) ──
// A phone or camera has no kernel driver: the desktop's xmtp, run as the user, talks to it
// (MTP/PTP) through its /dev/usb nodes, which are root's. media.grant hands one device's
// nodes to the user at the screen, if it is a phone or camera, and they're given back
// when that session ends (unplugged, they go anyway: a new one is root's).

uid_t seatOwnerUid();                         // (below, beside the seat)
std::map<std::string, uid_t> g_media_granted; // "bus.address" → to whom

// The caller may have a device: a user, and the one at the screen if one has it.
int32_t mayHaveDevices(uid_t caller, gid_t& gid) {
    const passwd* pw = caller == 0 || caller == static_cast<uid_t>(-1) ? nullptr : ::getpwuid(caller);
    if (!pw) return -EPERM;
    gid = pw->pw_gid;
    const uid_t owner = seatOwnerUid();
    return owner == static_cast<uid_t>(-1) || owner == caller ? 0 : -EPERM;
}

// Its nodes in /dev/usb ("1.8.0", "1.8.1", …) given to uid:gid with `mode`. How many.
int giveNodes(uint32_t bus, uint32_t addr, uid_t uid, gid_t gid, mode_t mode) {
    const int dir = ::open("/dev/usb", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0) return 0;
    DIR* d = ::fdopendir(::dup(dir));
    const std::string prefix = std::to_string(bus) + "." + std::to_string(addr) + ".";
    int n = 0;
    while (d)
        if (const dirent* e = ::readdir(d)) {
            const std::string_view name = e->d_name;
            if (!name.starts_with(prefix) || name.size() == prefix.size() || name.size() > prefix.size() + 3) continue;
            if (!std::all_of(name.begin() + static_cast<long>(prefix.size()), name.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
            if (::fchownat(dir, e->d_name, uid, gid, AT_SYMLINK_NOFOLLOW) == 0 &&
                ::fchmodat(dir, e->d_name, mode, AT_SYMLINK_NOFOLLOW) == 0) ++n;
        } else break;
    if (d) ::closedir(d);
    ::close(dir);
    return n;
}

int32_t grantMedia(const std::string& arg, uid_t caller) {
    using namespace fbx::xserver;
    uint32_t bus = 0, addr = 0;
    if (!usbmedia::parseAddress(arg, bus, addr)) return -EINVAL;
    gid_t gid = 0;
    if (const int32_t r = mayHaveDevices(caller, gid); r != 0) return r;
    const std::string ugen = "ugen" + std::to_string(bus) + "." + std::to_string(addr);
    // Not one a driver has (a disk, a keyboard): only those nobody else is using.
    if (usbmedia::unclaimed({ugen}, captureFixed("/usr/sbin/devinfo", {"devinfo", "-v"})).empty()) return -EBUSY;
    const auto kind = usbmedia::kindOf(captureFixed("/usr/sbin/usbconfig", {"usbconfig", "-d", ugen.c_str(), "dump_curr_config_desc"}));
    if (kind == usbmedia::Kind::None) return -ENODEV;
    if (giveNodes(bus, addr, caller, gid, 0600) == 0) return -ENODEV;
    g_media_granted[arg] = caller;
    return static_cast<int32_t>(kind);
}

// The session at the screen has ended: what it was given is root's again.
void revokeMedia() {
    for (const auto& [at, uid] : g_media_granted) {
        uint32_t bus = 0, addr = 0;
        if (fbx::xserver::usbmedia::parseAddress(at, bus, addr)) (void)giveNodes(bus, addr, 0, 5 /* operator */, 0660);
    }
    g_media_granted.clear();
}

// ── power.profile ──
// How the processor weighs speed against power: 0 (fastest) to 100 (least power), for
// each core. Without that control: the highest, a middle or the lowest of its speeds.
int32_t setPowerProfile(const std::string& profile) {
    int epp = profile == "performance" ? 0 : profile == "saver" ? 100 : 50;
    int ncpu = 1;
    size_t len = sizeof(ncpu);
    (void)::sysctlbyname("hw.ncpu", &ncpu, &len, nullptr, 0);
    int done = 0, err = ENOTSUP;
    for (int i = 0; i < ncpu; ++i)
        for (const char* driver : {"hwpstate_intel", "hwpstate_amd"})
            if (::sysctlbyname(("dev." + std::string(driver) + "." + std::to_string(i) + ".epp").c_str(),
                               nullptr, nullptr, &epp, sizeof(epp)) == 0) ++done;
            else if (errno != ENOENT) err = errno;
    if (done > 0) return 0;

    char levels[1024] = {};
    len = sizeof(levels) - 1;
    if (::sysctlbyname("dev.cpu.0.freq_levels", levels, &len, nullptr, 0) != 0) return -err;
    std::vector<int> mhz;                           // "2400/35000 2200/…", highest first
    for (char* p = levels; *p;) {
        mhz.push_back(static_cast<int>(std::strtol(p, &p, 10)));
        while (*p && *p != ' ') ++p;
        while (*p == ' ') ++p;
    }
    if (mhz.size() < 2) return -err;
    int want = epp == 0 ? mhz.front() : epp == 100 ? mhz.back() : mhz[mhz.size() / 2];
    return ::sysctlbyname("dev.cpu.0.freq", nullptr, nullptr, &want, sizeof(want)) == 0 ? 0 : -errno;
}

// ── vpn.import / vpn.up / vpn.down (what a configuration may say: vpn_conf.h) ──
// No wg-quick and no shell: the few commands it takes are fixed, with checked values.
constexpr const char* kVpnMark = "# Added in FreeBSD-X Settings\n";
std::string g_vpn_dir = "/etc/wireguard";
std::string g_vpn_run = "/var/run";

std::string readOwn(const std::string& path, size_t max, int32_t& err) {
    err = 0;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { err = -errno; return {}; }
    struct stat st{};
    std::string text;
    if (::fstat(fd, &st) != 0) err = -errno;
    else if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || static_cast<size_t>(st.st_size) > max) err = -EPERM;
    else {
        text.resize(static_cast<size_t>(st.st_size));
        if (::pread(fd, text.data(), text.size(), 0) != static_cast<ssize_t>(text.size())) err = -EIO;
    }
    ::close(fd);
    return err ? std::string{} : text;
}

// A new file beside `path`, then in its place, for root alone.
int32_t writeOwn(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".freebsdx";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -errno;
    int32_t err = 0;
    if (::write(fd, text.data(), text.size()) != static_cast<ssize_t>(text.size())) err = -EIO;
    ::close(fd);
    if (!err && ::rename(tmp.c_str(), path.c_str()) != 0) err = -errno;
    if (err) ::unlink(tmp.c_str());
    return err;
}

// A printer on the network, for everyone at this computer: a line in the printers file, which
// everyone may read and only root writes. Whether it prints without a driver, the desktop asked
// it before it asked for this (xprint state).
int32_t addPrinter(const std::string& arg) {
    namespace po = fbx::xserver::printerops;
    const auto a = po::read(arg);
    if (!a) return -EINVAL;
    const std::string path = po::kPrintersFile;
    const std::string dir = path.substr(0, path.rfind('/'));
    if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -errno;
    int32_t err = 0;
    const std::string text = readOwn(path, 1 << 20, err);
    if (err && err != -ENOENT) return err;
    const auto now = po::readList(text);
    if (std::any_of(now.begin(), now.end(), [&](const po::Add& p) { return p.name == a->name; })) return -EEXIST;
    if (now.size() >= po::kMostPrinters) return -ENOSPC;
    std::string out;                                  // (only what reads right is kept)
    for (const auto& p : now) out += po::listLine(p);
    out += po::listLine(*a);
    if (const int32_t e = writeOwn(path, out)) return e;
    return ::chmod(path.c_str(), 0644) == 0 ? 0 : -errno;
}

// One taken away: its line left out of the printers file.
int32_t removePrinter(const std::string& name) {
    namespace po = fbx::xserver::printerops;
    if (!po::queueName(name)) return -EINVAL;
    int32_t err = 0;
    const std::string text = readOwn(po::kPrintersFile, 1 << 20, err);
    if (err) return err;
    std::string out;
    bool found = false;
    for (const auto& p : po::readList(text)) {
        if (p.name == name) found = true;
        else out += po::listLine(p);
    }
    if (!found) return -ENOENT;
    if (const int32_t e = writeOwn(po::kPrintersFile, out)) return e;
    return ::chmod(po::kPrintersFile, 0644) == 0 ? 0 : -errno;
}

int32_t importVpn(const std::string& arg) {
    std::string name;
    fbx::xserver::vpn::Conf conf;
    if (!fbx::xserver::vpn::parseImport(arg, name, conf)) return -EINVAL;
    if (::mkdir(g_vpn_dir.c_str(), 0700) != 0 && errno != EEXIST) return -errno;
    const std::string path = g_vpn_dir + "/" + name + ".conf";
    int32_t err = 0;
    const std::string old = readOwn(path, 1 << 20, err);
    // One put there by hand stays: only those added here are replaced.
    if (err != -ENOENT && (err != 0 || old.compare(0, std::strlen(kVpnMark), kVpnMark) != 0)) return -EEXIST;
    return writeOwn(path, kVpnMark + fbx::xserver::vpn::write(conf, true));
}

bool ifaceExists(const std::string& name) { return ::if_nametoindex(name.c_str()) != 0; }

int32_t downVpn(const std::string& name) {
    // Only what vpn.up brought up: a tunnel set up some other way isn't ours to take down.
    const std::string state = g_vpn_run + "/freebsdx-vpn." + name;
    int32_t err = 0;
    const std::string route = readOwn(state, 256, err);
    if (err) return err == -ENOENT ? -ENODEV : err;
    (void)runFixed("/sbin/resolvconf", {"resolvconf", "-f", "-d", name.c_str()});
    if (!route.empty())
        (void)runFixed("/sbin/route", {"route", "-q", "-n", "delete", route.find(':') == std::string::npos ? "-inet" : "-inet6",
                                       "-host", route.c_str()});
    if (ifaceExists(name) && runFixed("/sbin/ifconfig", {"ifconfig", name.c_str(), "destroy"}) != 0) return -EIO;
    ::unlink(state.c_str());
    return 0;
}

// What vpn.up brought up, or what there is to bring up.
std::vector<std::string> vpnNames(const std::string& dir, std::string_view before, std::string_view after) {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            std::string_view n = e->d_name;
            if (n.size() <= before.size() + after.size() || n.substr(0, before.size()) != before ||
                n.substr(n.size() - after.size()) != after) continue;
            n = n.substr(before.size(), n.size() - before.size() - after.size());
            if (fbx::xserver::vpn::ifaceName(n)) names.emplace_back(n);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}

int32_t upVpn(std::string name) {
    using namespace fbx::xserver;
    if (name.empty()) {
        const auto all = vpnNames(g_vpn_dir, "", ".conf");
        if (all.empty()) return -ENOENT;
        name = all.front();
    }
    int32_t err = 0;
    std::string text = readOwn(g_vpn_dir + "/" + name + ".conf", 16384, err);
    if (err) return err;
    vpn::Conf conf;
    const auto parsed = vpn::parse(text, conf);
    ::explicit_bzero(text.data(), text.size());
    if (parsed != vpn::Result::Ok) return parsed == vpn::Result::HasCommands ? -EPERM : -EFTYPE;
    if (ifaceExists(name)) return -EALREADY;

    (void)runFixed("/sbin/kldload", {"kldload", "-n", "if_wg"});
    if (runFixed("/sbin/ifconfig", {"ifconfig", "wg", "create", "name", name.c_str()}) != 0) return -EIO;
    if ((err = writeOwn(g_vpn_run + "/freebsdx-vpn." + name, "")) != 0) {
        (void)runFixed("/sbin/ifconfig", {"ifconfig", name.c_str(), "destroy"});
        return err;
    }
    // From here on, whatever fails takes all of it down again.
    const auto failed = [&] { (void)downVpn(name); return -EIO; };
    std::string own = vpn::write(conf, false);
    const int set = runFixed("/usr/bin/wg", {"wg", "setconf", name.c_str(), "/dev/stdin"}, own.c_str());
    ::explicit_bzero(own.data(), own.size());
    if (set != 0) return failed();
    for (const auto& a : conf.address) {
        const std::string ip = vpn::text(a);
        if (runFixed("/sbin/ifconfig", {"ifconfig", name.c_str(), a.v6 ? "inet6" : "inet", ip.c_str(), "alias"}) != 0) return failed();
    }
    const std::string mtu = std::to_string(conf.mtu ? conf.mtu : 1420);
    if (runFixed("/sbin/ifconfig", {"ifconfig", name.c_str(), "mtu", mtu.c_str(), "up"}) != 0) return failed();

    bool all4 = false, all6 = false;
    for (const auto& p : conf.peers) for (const auto& a : p.allowed) if (a.bits == 0) (a.v6 ? all6 : all4) = true;
    if (all4 || all6) {
        // Everything goes through the tunnel but the tunnel itself: its server keeps the
        // way there is now. (wg knows the address the server's name stood for.)
        std::istringstream in(captureFixed("/usr/bin/wg", {"wg", "show", name.c_str(), "endpoints"}));
        std::string peer, at;
        while (in >> peer >> at) {
            if (at.rfind(':') == std::string::npos) continue;
            std::string ip = at.substr(0, at.rfind(':'));
            if (ip.size() > 2 && ip.front() == '[') ip = ip.substr(1, ip.size() - 2);
            vpn::Cidr server;
            if (!vpn::detail::cidr(ip, server) || !(server.v6 ? all6 : all4)) continue;
            const char* family = server.v6 ? "-inet6" : "-inet";
            std::istringstream way(captureFixed("/sbin/route", {"route", "-n", "get", family, server.ip.c_str()}));
            std::string line, gateway;
            while (std::getline(way, line))
                if (const size_t g = line.find("gateway: "); g != std::string::npos) gateway = line.substr(g + 9);
            vpn::Cidr gw;
            if (gateway.empty() || gateway.find('/') != std::string::npos) continue;      // on our own network
            if (!vpn::detail::cidr(gateway.substr(0, gateway.find('%')), gw)) continue;
            if (runFixed("/sbin/route", {"route", "-q", "-n", "add", family, "-host", server.ip.c_str(), gateway.c_str()}) != 0) return failed();
            if (writeOwn(g_vpn_run + "/freebsdx-vpn." + name, server.ip) != 0) return failed();
            break;                                  // (one server is what such a VPN has)
        }
    }
    for (const auto& p : conf.peers)
        for (const auto& a : p.allowed) {
            // All of it as two halves, which win over the default route and leave it there.
            std::vector<std::string> nets{vpn::text(a)};
            if (a.bits == 0) nets = a.v6 ? std::vector<std::string>{"::/1", "8000::/1"} : std::vector<std::string>{"0.0.0.0/1", "128.0.0.0/1"};
            for (const auto& n : nets)              // (one its address covers already is there: fine)
                (void)runFixed("/sbin/route", {"route", "-q", "-n", "add", a.v6 ? "-inet6" : "-inet", n.c_str(), "-interface", name.c_str()});
        }
    if (!conf.dns.empty()) {
        std::string body;
        for (const auto& d : conf.dns) body += "nameserver " + d.ip + "\n";
        if (runFixed("/sbin/resolvconf", {"resolvconf", "-x", "-a", name.c_str()}, body.c_str()) != 0) return failed();
    }
    return 0;
}

int32_t downVpns(const std::string& name) {
    if (!name.empty()) return downVpn(name);
    int32_t err = 0;
    const auto all = vpnNames(g_vpn_run, "freebsdx-vpn.", "");
    for (const auto& n : all) if (const int32_t r = downVpn(n); r != 0) err = r;
    return all.empty() ? -ENODEV : err;
}

// ── zfs.snapshot ──
// Of the dataset the caller's home folder is on, named by the time; nothing else can be
// named, and nothing here deletes one or goes back to one.
int32_t snapshotHome(uid_t caller_uid) {
    if (caller_uid == 0 || caller_uid == static_cast<uid_t>(-1)) return -EPERM;
    const passwd* pw = ::getpwuid(caller_uid);
    struct statfs fs{};
    if (!pw || !pw->pw_dir || ::statfs(pw->pw_dir, &fs) != 0) return -ENOENT;
    if (std::strcmp(fs.f_fstypename, "zfs") != 0) return -EFTYPE;
    const std::time_t t = std::time(nullptr);
    std::tm local{};
    char name[40];
    if (!::localtime_r(&t, &local) || std::strftime(name, sizeof(name), "@snap-%Y-%m-%dT%H%M%S", &local) == 0) return -EIO;
    const std::string spec = std::string(fs.f_mntfromname) + name;
    return runFixed("/sbin/zfs", {"zfs", "snapshot", spec.c_str()}) == 0 ? 0 : -EIO;
}

// ── account.* (#37) ──
// The caller's own picture, name and password; people added or removed by an
// administrator. pw(8) with a fixed command line does the changing. Tests
// (XSESSIOND_ACCOUNTS=<folder>) work on <folder>/etc, a made-up one: pw -V, homes in
// <folder>/home, pictures in <folder>/faces, the current password checked by crypt(3)
// there (PAM only knows the real accounts).
// ── A modem (modem_ops.h, ROADMAP "Mobile internet") ──
// umbctl for an MBIM one, given its words on stdin (never its command line); ifconfig; dhclient
// for one that is a network card. Online means an address, a default route if there was none
// (Wi-Fi, there first, stays the way out) and the DNS servers the modem gave. The programs are
// the system's; a test gives its own folder of stand-ins (XSESSIOND_MODEM_TOOLS: root's
// environment, as XSESSIOND_ACCOUNTS is).
std::string g_modem_tools;           // (XSESSIOND_MODEM_TOOLS, read before the environment's wiped)
std::string modemTool(const char* name, const char* real) {
    return g_modem_tools.empty() ? std::string(real) : g_modem_tools + "/" + name;
}

// The interface's IPv4 address and the other end's (a point-to-point link's gateway).
bool modemAddress(const std::string& iface, in_addr& addr, in_addr& peer) {
    if (!g_modem_tools.empty()) {                                              // (a test's: a file)
        std::ifstream in(g_modem_tools + "/" + iface + ".address");
        std::string a, b;
        return in >> a >> b && ::inet_pton(AF_INET, a.c_str(), &addr) == 1 && ::inet_pton(AF_INET, b.c_str(), &peer) == 1;
    }
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return false;
    bool found = false;
    for (ifaddrs* i = all; i && !found; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || iface != i->ifa_name) continue;
        addr = reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr;
        peer = i->ifa_dstaddr && i->ifa_dstaddr->sa_family == AF_INET ? reinterpret_cast<sockaddr_in*>(i->ifa_dstaddr)->sin_addr : in_addr{};
        found = true;
    }
    ::freeifaddrs(all);
    return found;
}

// The DNS servers an MBIM modem was given (the driver's status; its APN password wiped at once).
std::string modemDns(const std::string& iface) {
    if (!g_modem_tools.empty()) {
        std::ifstream in(g_modem_tools + "/" + iface + ".dns");
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
    namespace mi = fbx::xserver::modem;
    mi::UmbInfo info{};
    ifreq ifr{};
    std::strncpy(ifr.ifr_name, iface.c_str(), sizeof(ifr.ifr_name) - 1);
    ifr.ifr_data = reinterpret_cast<caddr_t>(&info);
    const int s = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return {};
    const bool ok = ::ioctl(s, SIOCGUMBINFO, &ifr) == 0;
    ::close(s);
    mi::forget(info);
    return ok ? fbx::xserver::modemops::resolvConf(info.ipv4dns, 2) : std::string{};
}

int32_t modemPin(const std::string& arg) {
    namespace mo = fbx::xserver::modemops;
    auto p = mo::readPin(arg);
    if (!p) return -EINVAL;
    std::string words = mo::umbctlPin(*p);
    const std::string tool = modemTool("umbctl", "/sbin/umbctl");
    const int rc = runFixed(tool.c_str(), {"umbctl", "-f", "/dev/stdin", p->iface.c_str()}, words.c_str());
    ::explicit_bzero(words.data(), words.size());
    ::explicit_bzero(p->pin.data(), p->pin.size());
    std::fprintf(stderr, "xsessiond: a PIN given to %s's SIM%s\n", p->iface.c_str(), rc == 0 ? "" : ": umbctl refused it");
    return rc == 0 ? 0 : -EIO;
}

int32_t modemConnect(const std::string& arg) {
    namespace mo = fbx::xserver::modemops;
    auto c = mo::readConnect(arg);
    if (!c) return -EINVAL;
    const std::string ifconfig = modemTool("ifconfig", "/sbin/ifconfig");
    if (mo::isMbim(c->iface)) {
        std::string words = mo::umbctlConnect(*c);
        const std::string tool = modemTool("umbctl", "/sbin/umbctl");
        const int rc = runFixed(tool.c_str(), {"umbctl", "-f", "/dev/stdin", c->iface.c_str()}, words.c_str());
        ::explicit_bzero(words.data(), words.size());
        ::explicit_bzero(c->password.data(), c->password.size());
        if (rc != 0) return -EIO;
    }
    if (runFixed(ifconfig.c_str(), {"ifconfig", c->iface.c_str(), "up"}) != 0) return -EIO;
    if (!mo::isMbim(c->iface)) {                       // (the dongle hands out its address)
        const std::string dhclient = modemTool("dhclient", "/sbin/dhclient");
        if (runFixed(dhclient.c_str(), {"dhclient", c->iface.c_str()}) != 0) return -EHOSTUNREACH;
    }
    in_addr addr{}, peer{};
    bool got = false;
    for (int i = 0; i < 60 && !(got = modemAddress(c->iface, addr, peer)); ++i) ::usleep(500000);
    if (!got) {
        std::fprintf(stderr, "xsessiond: %s got no address in 30 s\n", c->iface.c_str());
        return -ETIMEDOUT;
    }
    if (mo::isMbim(c->iface)) {
        const std::string route = modemTool("route", "/sbin/route");
        char gw[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &peer, gw, sizeof(gw));
        const bool has_default = runFixed(route.c_str(), {"route", "-n", "-q", "get", "default"}) == 0;
        if (!has_default && peer.s_addr != 0) (void)runFixed(route.c_str(), {"route", "-q", "add", "default", gw});
        if (const std::string dns = modemDns(c->iface); !dns.empty()) {
            const std::string resolvconf = modemTool("resolvconf", "/sbin/resolvconf");
            (void)runFixed(resolvconf.c_str(), {"resolvconf", "-a", c->iface.c_str()}, dns.c_str());
        }
        std::fprintf(stderr, "xsessiond: %s online%s\n", c->iface.c_str(), has_default ? " (the way out stays the one there was)" : "");
    } else {
        std::fprintf(stderr, "xsessiond: %s online\n", c->iface.c_str());
    }
    return 0;
}

int32_t modemDisconnect(const std::string& iface) {
    namespace mo = fbx::xserver::modemops;
    if (!mo::disconnectOk(iface)) return -EINVAL;
    const std::string ifconfig = modemTool("ifconfig", "/sbin/ifconfig");
    const std::string resolvconf = modemTool("resolvconf", "/sbin/resolvconf");
    (void)runFixed(resolvconf.c_str(), {"resolvconf", "-d", iface.c_str()});
    const int rc = runFixed(ifconfig.c_str(), {"ifconfig", iface.c_str(), "down"});
    std::fprintf(stderr, "xsessiond: %s offline\n", iface.c_str());
    return rc == 0 ? 0 : -EIO;
}

// Wi-Fi with an address, and the router its DHCP lease gave (dhclient's lease file: the last
// "option routers"). A test's is a file: "wlan0 192.168.7.1".
bool wifiWay(std::string& wlan, std::string& router) {
    if (!g_modem_tools.empty()) {
        std::ifstream in(g_modem_tools + "/wifi.way");
        return static_cast<bool>(in >> wlan >> router);
    }
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return false;
    for (ifaddrs* i = all; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && std::strncmp(i->ifa_name, "wlan", 4) == 0) { wlan = i->ifa_name; break; }
    ::freeifaddrs(all);
    if (wlan.empty()) return false;
    std::ifstream lease("/var/db/dhclient.leases." + wlan);
    for (std::string line; std::getline(lease, line);) {
        const size_t at = line.find("option routers ");
        if (at == std::string::npos) continue;
        std::string r = line.substr(at + 15);
        r = r.substr(0, r.find_first_of(",; "));
        in_addr a{};
        if (::inet_pton(AF_INET, r.c_str(), &a) == 1) router = r;
    }
    return !router.empty();
}

// The way out, looked at again as Wi-Fi comes and goes while the modem is online. FreeBSD's
// dhclient doesn't replace a default route that's there: Wi-Fi joined after the modem would
// have left the computer on mobile data. While Wi-Fi has an address, its router is the way out
// and an MBIM modem's DNS servers are taken away (a carrier's often answer only its own
// network); without Wi-Fi, the modem's way and servers come back.
int32_t modemRoute(const std::string& iface) {
    namespace mo = fbx::xserver::modemops;
    if (!mo::disconnectOk(iface)) return -EINVAL;
    const std::string route = modemTool("route", "/sbin/route");
    const std::string resolvconf = modemTool("resolvconf", "/sbin/resolvconf");
    std::string via;                                       // (the interface the way out is on now)
    std::istringstream out(captureFixed(route.c_str(), {"route", "-n", "get", "default"}));
    for (std::string line; std::getline(out, line);)
        if (const size_t at = line.find("interface: "); at != std::string::npos) via = line.substr(at + 11);
    std::string wlan, router;
    if (wifiWay(wlan, router)) {
        if (via == wlan) return 0;
        const int rc = via.empty() ? runFixed(route.c_str(), {"route", "-q", "add", "default", router.c_str()})
                                   : runFixed(route.c_str(), {"route", "-q", "change", "default", router.c_str()});
        if (mo::isMbim(iface)) (void)runFixed(resolvconf.c_str(), {"resolvconf", "-d", iface.c_str()});
        std::fprintf(stderr, "xsessiond: the way out is %s's again, not %s's%s\n", wlan.c_str(), iface.c_str(), rc == 0 ? "" : ": route refused");
        return rc == 0 ? 0 : -EIO;
    }
    if (!via.empty() || !mo::isMbim(iface)) return 0;     // (a network card's dhclient keeps its own)
    in_addr addr{}, peer{};
    if (!modemAddress(iface, addr, peer) || peer.s_addr == 0) return 0;
    char gw[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &peer, gw, sizeof(gw));
    const int rc = runFixed(route.c_str(), {"route", "-q", "add", "default", gw});
    if (const std::string dns = modemDns(iface); !dns.empty())
        (void)runFixed(resolvconf.c_str(), {"resolvconf", "-a", iface.c_str()}, dns.c_str());
    std::fprintf(stderr, "xsessiond: no Wi-Fi: the way out is %s's%s\n", iface.c_str(), rc == 0 ? "" : ": route refused");
    return rc == 0 ? 0 : -EIO;
}

std::string g_accounts_test;
std::mutex  g_accounts_mu;          // (one pw at a time)

namespace acc = fbx::xserver::accounts;

std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
std::string etcDir()   { return g_accounts_test.empty() ? "/etc" : g_accounts_test + "/etc"; }
std::string facesDir() { return g_accounts_test.empty() ? std::string(acc::kFacesDir) : g_accounts_test + "/faces"; }
acc::Where where() {
    if (g_accounts_test.empty()) return {};
    return {g_accounts_test + "/etc", g_accounts_test + "/home"};
}
std::vector<acc::Person> everyone() { return acc::readPasswd(slurp(etcDir() + "/passwd")); }

int runPw(const std::vector<std::string>& args, const std::string* input = nullptr) {
    std::vector<const char*> argv;
    for (const auto& a : args) argv.push_back(a.c_str());
    std::string line;
    if (input) line = *input + "\n";
    const int rc = runFixed("/usr/sbin/pw", argv, input ? line.c_str() : nullptr);
    if (!line.empty()) ::explicit_bzero(line.data(), line.size());
    return rc;
}

// In wheel (its own members, or gid 0 as a primary group): the root actions
// privops::needsAdministrator names are theirs alone. root is.
bool isAdministrator(uid_t uid) {
    if (uid == 0) return true;
    if (uid == static_cast<uid_t>(-1)) return false;
    const auto all = everyone();
    const acc::Person* me = acc::byUid(all, uid);
    return me && acc::isAdmin(me->login, acc::admins(slurp(etcDir() + "/group"), all));
}

// The PINs' file (pin.h): root's. (Tests, XSESSIOND_ACCOUNTS: <folder>/pins.)
std::string pinsFile() {
    return g_accounts_test.empty() ? std::string(fbx::xserver::pin::kPinsFile) : g_accounts_test + "/pins";
}

// Is this the caller's password? PAM, or crypt(3) on the made-up accounts.
// Each person's PIN gate (pin.h), in memory alone: after a restart, the password first.
fbx::xserver::pin::Gates g_pins;

bool passwordRight(const std::string& login, std::string_view password) {
    std::string pw(password);
    bool ok = false;
    if (g_accounts_test.empty()) {
        Session s;
        ok = session_authenticate(s, login, pw);
        if (s.pamh) { pam_end(s.pamh, PAM_SUCCESS); s.pamh = nullptr; }
    } else {
        std::istringstream in(slurp(etcDir() + "/master.passwd"));
        for (std::string l; std::getline(in, l);) {
            const auto f = acc::fields(l, ':');
            if (f.size() < 2 || f[0] != login || f[1].empty() || f[1] == "*") continue;
            const std::string hash(f[1]);
            const char* c = ::crypt(pw.c_str(), hash.c_str());
            ok = c && hash == c;
        }
    }
    ::explicit_bzero(pw.data(), pw.size());
    if (!ok) ::sleep(2);                  // (a wrong one costs time: no quick guessing)
    else {
        g_pins.of(login).passwordGiven(::time(nullptr));
        g_password_right_for = login;     // (beside: told to the daemon as it ends, besideEnded)
    }
    return ok;
}

// What ran beside has ended: a password found right there renews its person's PIN gate here.
void besideEnded(int status) {
    if (WIFEXITED(status) && WEXITSTATUS(status) == kBesidePasswordGiven && !g_beside_login.empty())
        g_pins.of(g_beside_login).passwordGiven(::time(nullptr));
    g_beside_pid = -1;
    g_beside_login.clear();
}

void reapBeside() {
    int status = 0;
    if (g_beside_pid > 0 && ::waitpid(g_beside_pid, &status, WNOHANG) == g_beside_pid) besideEnded(status);
}

// disk.password: of the encrypted (GELI) partition the running system is on (disk_password.h).
// `geli attach -C` tries a password and opens nothing.
// (Tests, XSESSIOND_ACCOUNTS: <folder>/disk-password is the disk.)
int32_t diskPassword(const std::string& arg) {
    const std::string made_up = g_accounts_test + "/disk-password";
    std::string part;
    if (g_accounts_test.empty()) {
        struct statfs fs{};
        if (::statfs("/", &fs) != 0 || std::strcmp(fs.f_fstypename, "zfs") != 0) return -ENOENT;
        const std::string root = fs.f_mntfromname, pool = root.substr(0, root.find('/'));
        part = fbx::xserver::diskops::encryptedUnder(captureFixed("/sbin/zpool", {"zpool", "list", "-vHP", pool.c_str()}));
    } else if (::access(made_up.c_str(), F_OK) == 0) part = "made-up";
    if (part.empty()) return -ENOENT;
    if (arg.empty()) return 0;
    const auto c = fbx::xserver::install::readDiskPasswordChange(arg);
    if (!c) return -EINVAL;
    struct Geli {
        std::string dev;
        bool run(std::vector<const char*> argv, std::string_view password) const {
            std::string line(password);
            line += '\n';
            argv.push_back(dev.c_str());
            const bool ok = runFixed("/sbin/geli", argv, line.c_str()) == 0;
            ::explicit_bzero(line.data(), line.size());
            return ok;
        }
        static const char* no(int slot) { return slot ? "1" : "0"; }
        unsigned used() const { return fbx::xserver::diskops::slotsUsed(captureFixed("/sbin/geli", {"geli", "dump", dev.c_str()})); }
        bool opens(int slot, std::string_view p) const { return run({"geli", "attach", "-C", "-n", no(slot), "-j", "-"}, p); }
        bool set(int slot, std::string_view p) const { return run({"geli", "setkey", "-n", no(slot), "-J", "-"}, p); }
        bool empty(int slot) const { return runFixed("/sbin/geli", {"geli", "delkey", "-n", no(slot), dev.c_str()}) == 0; }
    };
    struct MadeUp {
        std::string at, spare = {};
        unsigned used() const { return 1; }
        bool opens(int slot, std::string_view p) const { return (slot ? spare : slurp(at)) == p; }
        bool set(int slot, std::string_view p) { if (!slot) return false; spare = p; return true; }
        bool empty(int) { std::ofstream(at, std::ios::trunc) << spare; return true; }
    };
    std::lock_guard lock(g_accounts_mu);
    Geli geli{"/dev/" + part};
    MadeUp made{made_up};
    const int32_t rc = g_accounts_test.empty() ? fbx::xserver::diskops::changePassword(geli, c->current, c->next)
                                               : fbx::xserver::diskops::changePassword(made, c->current, c->next);
    if (rc == -EACCES) ::sleep(2);        // (a wrong one costs time: no quick guessing)
    else if (rc != 0)
        std::fprintf(stderr, "xsessiond: the disk's password couldn't be changed; the current one %s\n",
                     rc == -EIO ? "still opens it" : "DOESN'T OPEN IT ANY MORE: copy the files off it before restarting");
    return rc;
}

int32_t setPicture(const std::string& arg, uid_t caller) {
    const auto all = everyone();
    const acc::Person* me = acc::byUid(all, caller);
    if (!me || !acc::isPerson(*me)) return -EPERM;
    const std::string dir = facesDir(), to = dir + "/" + me->login;
    if (arg == "0") return ::unlink(to.c_str()) == 0 || errno == ENOENT ? 0 : -errno;
    const std::string from = me->home + "/" + std::string(acc::kPictureIn);
    const int fd = ::open(from.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -ENOENT;
    struct Closer { int fd; ~Closer() { ::close(fd); } } closer{fd};
    struct stat st{};
    // Theirs, a plain file, not a second name for someone else's, not too big.
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != caller || st.st_nlink != 1 ||
        st.st_size < 8 || static_cast<size_t>(st.st_size) > acc::kPictureMax)
        return -EPERM;
    std::vector<uint8_t> bytes(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < bytes.size()) {
        const ssize_t n = ::read(fd, bytes.data() + got, bytes.size() - got);
        if (n <= 0) return -EIO;
        got += static_cast<size_t>(n);
    }
    if (!acc::pictureKind(bytes.data(), bytes.size())) return -EFTYPE;
    if (g_accounts_test.empty()) (void)::mkdir("/var/db/freebsd-x", 0755);
    (void)::mkdir(dir.c_str(), 0755);
    const std::string tmp = to + ".new";
    const int out = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (out < 0) return -errno;
    const bool written = ::write(out, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size());
    ::fchmod(out, 0644);
    ::close(out);
    if (!written || ::rename(tmp.c_str(), to.c_str()) != 0) { ::unlink(tmp.c_str()); return -EIO; }
    return 0;
}

int32_t accountOp(const std::string& verb, const std::string& arg, uid_t caller) {
    using namespace fbx::xserver::privops;
    if (caller == 0 || caller == static_cast<uid_t>(-1)) return -EPERM;
    std::lock_guard lock(g_accounts_mu);
    if (verb == kAccountPicture) return setPicture(arg, caller);
    const auto all = everyone();
    const acc::Person* me = acc::byUid(all, caller);
    if (!me || !acc::isPerson(*me)) return -EPERM;
    const auto admins = acc::admins(slurp(etcDir() + "/group"), all);
    if (verb == kAccountName)
        return runPw(acc::nameArgv(where(), me->login, arg)) == 0 ? 0 : -EIO;
    if (verb == kAccountSharing) {
        // What's kept is the NT hash other computers' SMB sign-ins are checked against, never
        // the password; root's alone (xsessiond gives each xsmbd what it needs, on a pipe).
        namespace sh = fbx::xserver::sharing;
        const std::string file = g_accounts_test.empty() ? std::string(sh::kPasswordsFile) : g_accounts_test + "/sharing-passwords";
        int32_t err = 0;
        const std::string text = readOwn(file, 65536, err);
        if (err && err != -ENOENT) return err;
        if (arg.empty()) return sh::hasPassword(text, me->login) ? 0 : -ENOENT;
        const size_t nl = arg.find('\n');
        if (nl == std::string::npos) return -EINVAL;
        if (!passwordRight(me->login, std::string_view(arg).substr(0, nl))) return -EACCES;
        std::string hex;
        if (nl + 1 < arg.size()) {
            auto k = fbx::xserver::smb::ntHash(std::string_view(arg).substr(nl + 1));
            hex = sh::hexOf(k.data(), k.size());
            ::explicit_bzero(k.data(), k.size());
        } else if (err == -ENOENT) {
            return 0;                                          // (none, and none was there)
        }
        const std::string dir = file.substr(0, file.rfind('/'));
        if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -errno;
        std::string next = sh::withPassword(text, me->login, hex);
        const int32_t e = writeOwn(file, next);
        ::explicit_bzero(hex.data(), hex.size());
        ::explicit_bzero(next.data(), next.size());
        return e;
    }
    if (verb == kAccountPin) {
        // A PIN for this computer alone (pin.h): its slow hash, in a file only root reads.
        namespace pn = fbx::xserver::pin;
        if (!pn::fitLogin(me->login)) return -EINVAL;
        const std::string file = pinsFile();
        int32_t err = 0;
        const std::string text = readOwn(file, 65536, err);
        if (err && err != -ENOENT) return err;
        if (arg.empty()) return pn::of(text, me->login) ? 0 : -ENOENT;
        const size_t nl = arg.find('\n');
        if (nl == std::string::npos) return -EINVAL;
        if (!passwordRight(me->login, std::string_view(arg).substr(0, nl))) return -EACCES;
        std::string h;
        if (nl + 1 < arg.size()) {
            const std::string_view pin = std::string_view(arg).substr(nl + 1);
            h = pn::hash(pin);
            if (h.empty()) return -EINVAL;
            h = pn::entry(pin, h);
        } else if (!pn::of(text, me->login)) {
            return 0;                                          // (none, and none was there)
        }
        const std::string dir = file.substr(0, file.rfind('/'));
        if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -errno;
        const int32_t e = writeOwn(file, pn::with(text, me->login, h));
        std::fprintf(stderr, "xsessiond: %s's PIN %s\n", me->login.c_str(), e ? "couldn't be kept" : h.empty() ? "removed" : "set");
        return e;
    }
    if (verb == kAccountPassword) {
        const auto c = acc::parsePasswordChange(arg);
        if (!c) return -EINVAL;
        if (!passwordRight(me->login, c->current)) return -EACCES;
        const std::string next(c->next);
        const int rc = runPw(acc::passwordArgv(where(), me->login), &next);
        return rc == 0 ? 0 : -EIO;
    }
    if (verb == kAccountAdd) {
        const auto p = acc::parseAdd(arg);
        if (!p) return -EINVAL;
        if (!acc::isAdmin(me->login, admins)) return -EPERM;
        if (acc::byLogin(all, p->login)) return -EEXIST;
        if (!g_accounts_test.empty()) (void)::mkdir((g_accounts_test + "/home").c_str(), 0755);
        const std::string password(p->password);
        if (runPw(acc::addArgv(where(), *p), &password) != 0) return -EIO;
        // (Made up accounts: pw -V makes no home, as root -m does; so it's made here.)
        if (!g_accounts_test.empty()) (void)::mkdir((g_accounts_test + "/home/" + std::string(p->login)).c_str(), 0700);
        return 0;
    }
    if (verb == kAccountRemove) {
        const auto r = acc::parseRemove(arg);
        if (!r) return -EINVAL;
        switch (acc::mayRemove(*me, r->login, all, admins)) {
        case acc::Refusal::NotAdmin:     return -EPERM;
        case acc::Refusal::Self:         return -EBUSY;
        case acc::Refusal::NoSuchPerson: return -ENOENT;
        case acc::Refusal::LastAdmin:    return -EMLINK;
        case acc::Refusal::None:         break;
        }
        if (runPw(acc::removeArgv(where(), r->login, r->delete_files)) != 0) return -EIO;
        if (!g_accounts_test.empty() && r->delete_files) {      // (nor does it take one away)
            std::error_code ec;
            std::filesystem::remove_all(g_accounts_test + "/home/" + std::string(r->login), ec);
        }
        (void)::unlink((facesDir() + "/" + std::string(r->login)).c_str());
        {
            int32_t err = 0;
            const std::string pins = readOwn(pinsFile(), 65536, err);
            if (!err && fbx::xserver::pin::of(pins, r->login))
                (void)writeOwn(pinsFile(), fbx::xserver::pin::with(pins, r->login, ""));
            g_pins.forget(std::string(r->login));
        }
        return 0;
    }
    return -EINVAL;
}

uid_t greeterUid();

// The first person of a computer that was given away: who may ask is in first_person.h.
int32_t firstPerson(const std::string& arg, uid_t caller) {
    namespace fp = fbx::xserver::firstperson;
    const bool test = !g_accounts_test.empty();
    const std::string mark = test ? g_accounts_test + "/new-computer" : std::string(fbx::xserver::recovery::kNewComputer);
    const uid_t greeter = greeterUid();
    if (!fp::mayAsk(fbx::xserver::systemMarked(mark.c_str(), test ? ::geteuid() : 0), everyone(),
                    greeter == static_cast<uid_t>(-1) ? std::nullopt : std::optional<uint32_t>(greeter), caller)) {
        std::fprintf(stderr, "xsessiond: no first person made: not asked by the sign-in screen of a computer nobody uses (uid %d)\n", static_cast<int>(caller));
        return -EPERM;
    }
    auto a = fp::read(arg);
    if (!a) return -EINVAL;
    for (auto& s : fp::steps(*a)) {
        const bool write = s.kind == fbx::xserver::install::Step::Kind::Write, pw = !write && s.argv[0] == "/usr/sbin/pw";
        if (test && !pw) {                              // (made up: said, not done; but for the mark)
            std::string all = write ? "write " + s.path : "";
            for (const auto& w : s.argv) all += w + " ";
            std::fprintf(stderr, "xsessiond: first person: %s\n", all.c_str());
            if (!write && s.argv.back() == fbx::xserver::recovery::kNewComputer) (void)::unlink(mark.c_str());
            continue;
        }
        int rc = 0;
        if (write) {
            const std::string beside = s.path + ".new";
            std::ofstream f(beside, std::ios::trunc);
            f << s.text;
            f.close();
            rc = f && ::chmod(beside.c_str(), 0644) == 0 && ::rename(beside.c_str(), s.path.c_str()) == 0 ? 0 : 1;
        } else {
            std::vector<const char*> argv;
            const std::string etc = etcDir();
            for (const auto& w : s.argv) {
                argv.push_back(w.c_str());
                if (test && argv.size() == 1) { argv.push_back("-V"); argv.push_back(etc.c_str()); }
            }
            rc = runFixed(s.argv[0].c_str(), argv, s.input.empty() ? nullptr : s.input.c_str());
            ::explicit_bzero(s.input.data(), s.input.size());
        }
        if (rc != 0) std::fprintf(stderr, "xsessiond: first person: %s: exit %d%s\n", (write ? s.path : s.argv[0]).c_str(), rc, s.may_fail ? ", which is fine here" : "");
        if (rc != 0 && !s.may_fail) return -EIO;
    }
    std::fprintf(stderr, "xsessiond: the first person of this computer is %s\n", a->login.c_str());
    ::explicit_bzero(a->password_hash.data(), a->password_hash.size());
    return 0;
}

// The listener on port 445 (main's), told when the list changes.
fbx::xserver::sharing::Listener* g_sharing = nullptr;

// sharing.set: the caller's folders, all of them, shared with other computers (or, none, not any
// more). Each is a real folder of theirs in their home: its path as it is (no link on the way),
// theirs, not hidden. One person's at a time.
int32_t setSharing(const std::string& arg, uid_t caller) {
    namespace sh = fbx::xserver::sharing;
    const auto shares = sh::readShares(arg);
    if (!shares || caller == 0 || caller == static_cast<uid_t>(-1)) return -EINVAL;
    const auto all = everyone();                       // (the made-up accounts' in tests)
    const acc::Person* me = acc::byUid(all, caller);
    char real_home[PATH_MAX];
    if (!me || me->home.empty() || !::realpath(me->home.c_str(), real_home)) return -ENOENT;
    const std::string home = real_home;   // (/home may be a link to /usr/home)
    for (const auto& s : *shares) {
        if (!sh::shareablePath(s.path, home)) return -EINVAL;
        char real[PATH_MAX];
        struct stat st{};
        if (!::realpath(s.path.c_str(), real) || s.path != real) return -EINVAL;
        if (::lstat(s.path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != caller) return -EINVAL;
    }
    const std::string file = g_sharing ? g_sharing->paths().sharing : std::string(sh::kSharingFile);
    int32_t err = 0;
    const std::string text = readOwn(file, 1 << 20, err);
    if (err && err != -ENOENT) return err;
    sh::Config next;
    if (const int e = sh::changeFor(sh::parseConfig(text), caller, *shares, next)) return -e;
    const std::string dir = file.substr(0, file.rfind('/'));
    if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -errno;
    if (const int32_t e = writeOwn(file, sh::on(next) ? sh::configText(next) : std::string{})) return e;
    if (::chmod(file.c_str(), 0644) != 0) return -errno;
    if (g_sharing) {
        if (const int e = g_sharing->reload()) return -e;      // (the port wasn't to be had)
        g_sharing->stopAll();      // (a connection keeps the folders it opened: each starts again with the new list)
    }
    return 0;
}

int32_t perform_privileged(const std::string& verb, const std::string& arg, uid_t caller_uid) {
    using namespace fbx::xserver::privops;
    if (verb == kSharingSet) return setSharing(arg, caller_uid);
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
    if (verb == kResolvConfAuto) {
        std::string now;
        if (const int fd = ::open("/etc/resolv.conf", O_RDONLY | O_CLOEXEC); fd >= 0) {
            char buf[256];
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            ::close(fd);
            if (n > 0) now.assign(buf, static_cast<size_t>(n));
        }
        // (resolvconf keeps what each network gave, also while the file is the user's own.)
        switch (fbx::xserver::dnsresolver::backToNetwork(now, captureFixed("/sbin/resolvconf", {"resolvconf", "-l"}))) {
        case fbx::xserver::dnsresolver::Back::NotOurs:   return 0;
        case fbx::xserver::dnsresolver::Back::NoneGiven: return -ENOENT;
        case fbx::xserver::dnsresolver::Back::Yes:       break;
        }
        return runFixed("/sbin/resolvconf", {"resolvconf", "-u"}) == 0 ? 0 : -EIO;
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
    if (verb == kFirewallState) {
        // Only root is told. Nothing's loaded for it: no pf, no firewall.
        if (::modfind("pf") < 0) return 0;
        const std::string info = captureFixed("/sbin/pfctl", {"pfctl", "-s", "info"});
        return info.empty() ? -EIO : fbx::xserver::firewall::parseEnabled(info) ? 1 : 0;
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
    if (verb == kWifiForget)
        return editSavedWifi(fbx::xserver::wifi::fromHex(arg), fbx::xserver::wifi::SavedEdit::Forget);
    if (verb == kWifiAuto)
        return editSavedWifi(fbx::xserver::wifi::fromHex(std::string_view(arg).substr(2)),
                             arg[0] == '1' ? fbx::xserver::wifi::SavedEdit::AutoOn
                                           : fbx::xserver::wifi::SavedEdit::AutoOff);
    if (verb == kWifiSave)     return saveWifi(arg);
    if (verb == kDiskMount)    return mountDisk(arg, caller_uid);
    if (verb == kDiskUnmount)  return unmountDisk(arg, caller_uid);
    if (verb == kDiskFormat)   return formatDisk(arg, caller_uid);
    if (verb == kDiskErase)    return eraseDisk(arg, caller_uid);
    if (verb == kDiskName)     return nameDisk(arg, caller_uid);
    if (verb == kMediaGrant)   return grantMedia(arg, caller_uid);
    if (verb == kPowerProfile) return setPowerProfile(arg);
    if (verb == kVpnImport)    return importVpn(arg);
    if (verb == kVpnUp)        return upVpn(arg);
    if (verb == fbx::xserver::modemops::kModemPin)        return modemPin(arg);
    if (verb == fbx::xserver::modemops::kModemConnect)    return modemConnect(arg);
    if (verb == fbx::xserver::modemops::kModemDisconnect) return modemDisconnect(arg);
    if (verb == fbx::xserver::modemops::kModemRoute)      return modemRoute(arg);
    if (verb == kVpnDown)      return downVpns(arg);
    if (verb == kZfsSnapshot)  return snapshotHome(caller_uid);
    if (verb == kPowerOff)     return shutDown("-p");
    if (verb == kPowerRestart) return arg == "recovery" ? restartToRecovery() : shutDown("-r");
    if (verb == kUpdateCheck) return startUpdate("check");
    if (verb == kUpdateInstall) return startUpdate("install");
    if (verb == kSharesInstall) return startUpdate("shares");
    if (verb == kInstallStart)   return g_install.start(arg);
    if (verb == kInstallCancel)  return g_install.cancel();
    if (verb == kRecoveryStart)  return g_recovery.start(arg);
    if (verb == kRecoveryCancel) return g_recovery.cancel();
    if (verb == kPowerSuspend) {
        // Asks ACPI for S3; acpiconf returns at once, devd's rc.suspend acks
        // and the kernel sleeps. At most once per 5 s awake (CLOCK_MONOTONIC
        // stops while asleep), so nothing can keep a machine bouncing in and
        // out of sleep.
        static timespec last{};
        timespec now{};
        ::clock_gettime(CLOCK_MONOTONIC, &now);
        if (last.tv_sec != 0 && now.tv_sec - last.tv_sec < 5) return -EBUSY;
        last = now;
        return runFixed("/usr/sbin/acpiconf", {"acpiconf", "-s", "3"}) == 0 ? 0 : -EIO;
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
            path = g_service.c_str();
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
// /etc/master.passwd.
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
    // from the event loop). This matches what seatd/libseat handed out. The flags the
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

// Every connection's Session, for NativeSeatOps (set in main()).
std::unordered_map<int, Session>* g_sessions = nullptr;

// --- Native seat: xsessiond does seatd's job itself ---------------------------
// The VT-switch state machine is SeatController (xsessiond_seat.h); these are
// the system calls behind it. The kernel asks for and returns the VT with
// signals (VT_PROCESS: SIGUSR1 = release, SIGUSR2 = acquire), which reach the
// poll loop through a self-pipe.

constexpr unsigned long kDrmSetMaster  = _IO('d', 0x1e);   // DRM_IOCTL_SET_MASTER
constexpr unsigned long kDrmDropMaster = _IO('d', 0x1f);   // DRM_IOCTL_DROP_MASTER

int g_sig_pipe[2] = {-1, -1};   // [0] read in the poll loop, [1] written by handlers

void on_vt_signal(int sig) {
    const int saved = errno;
    // R = release the VT, A = it's ours again, C = a child ended, H = read the sharing file
    // again (SIGHUP), T = stop (SIGTERM/SIGINT).
    const char c = sig == SIGUSR1 ? 'R' : sig == SIGUSR2 ? 'A' : sig == SIGCHLD ? 'C' : sig == SIGHUP ? 'H' : 'T';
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

// The screen held between two compositors (HoldScreen). The display device the
// last one had stays open here, and with it its last frame: closed, the kernel
// would blank the display. Let go a little after the next one has the seat.
constexpr int64_t kHeldAfterMs = 5000;
std::vector<int> g_held;             // the devices
int64_t g_held_until = 0;            // 0: until someone takes the seat
std::string g_console_screen;        // what the console had (console_screen.h)

void dropHeld() {
    for (int fd : g_held) ::close(fd);
    g_held.clear();
    g_held_until = 0;
}

// Keep the ending compositor's display devices, master and all: let go of, the
// driver would put the console's picture up until the next one has the device.
void keepScreen(Session& s) {
    dropHeld();
    for (auto it = s.devices.begin(); it != s.devices.end();) {
        if (s.kinds[it->first] != 'd') { ++it; continue; }
        g_held.push_back(it->second);
        s.kinds.erase(it->first);
        it = s.devices.erase(it);
    }
}

// The next one opens the display (or has its VT back): master is its now, straight
// from the last frame. (Opened with nobody master, a device is its opener's.)
void handHeldOver() {
    for (int fd : g_held) (void)::ioctl(fd, kDrmDropMaster, 0);
}

// Nobody followed: the console's own framebuffer back on the display, through
// the held device (the last compositor left that to us), and that closed.
void consoleOnScreen() {
    struct ModeCrtc {                // drm_mode.h's drm_mode_crtc
        uint64_t connectors;
        uint32_t count, crtc, fb, x, y, gamma, mode_valid;
        uint8_t  mode[ConsoleScreen::kModeBytes];
    };
    static_assert(sizeof(ModeCrtc) == 104);
    constexpr unsigned long kSetCrtc = _IOWR('d', 0xA2, ModeCrtc);
    const auto screens = parseConsoleScreens(g_console_screen);
    for (int fd : g_held) {
        if (!screens || ::ioctl(fd, kDrmSetMaster, 0) != 0) continue;
        for (const auto& s : *screens) {
            uint32_t connector = s.connector;
            ModeCrtc m{};
            m.crtc = s.crtc; m.fb = s.fb; m.x = s.x; m.y = s.y;
            if (s.on) {
                m.connectors = reinterpret_cast<uintptr_t>(&connector);
                m.count = m.mode_valid = 1;
                std::memcpy(m.mode, s.mode.data(), s.mode.size());
            }
            if (::ioctl(fd, kSetCrtc, &m) != 0) std::perror("xsessiond: the console's screen back");
        }
        (void)::ioctl(fd, kDrmDropMaster, 0);
    }
    dropHeld();
}

class NativeSeatOps final : public SeatOps {
public:
    bool takeVt(int owner_fd) override {
        if (!g_fake_vt_log.empty()) { fake_log("take"); return true; }
        // A VT of the desktop's own: a free one, with no shell on it. Even in K_CODE
        // the kernel hands each key to the VT's tty (as its key code), so on the VT
        // startx was run from, whatever was typed into the desktop also reached the
        // shell there: the "2" key is code 3, Ctrl+C; "=" is code 13, Return; others
        // are letters and punctuation. Only if there's no free VT: the compositor's
        // own (where startx ran), or the one the user is looking at.
        // VT numbers are 1-based; ttyv names are hex.
        int ctl = ::open("/dev/ttyv0", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (ctl < 0) { std::perror("xsessiond: open /dev/ttyv0"); return false; }
        int active = 0;
        const bool got = ::ioctl(ctl, VT_GETACTIVE, &active) == 0 && active >= 1;
        if (!got) { std::perror("xsessiond: VT_GETACTIVE"); ::close(ctl); return false; }
        const int free_vt = openFreeVt(ctl);
        ::close(ctl);
        if (free_vt > 0) {
            home_vt_ = active;
            return claimVt(free_vt);
        }
        std::fprintf(stderr, "xsessiond: no free VT; using the compositor's own\n");
        if (const int own = peer_vt(owner_fd); own > 0) {
            if (own != active)
                std::fprintf(stderr, "xsessiond: compositor's VT %d isn't the one in front (%d)\n",
                             own, active);
            active = own;
        }
        home_vt_ = 0;
        vt_fd_ = openVt(active);
        if (vt_fd_ < 0) { std::perror("xsessiond: open VT"); return false; }
        return claimVt(active);
    }

private:
    static int openVt(int n) {
        char path[32];
        std::snprintf(path, sizeof(path), "/dev/ttyv%x", n - 1);
        return ::open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
    }

    static constexpr int kMaxVt = 12;   // vt(4)'s VT_MAXWINDOWS

    static bool hasLoginPrompt(int n) {
        char name[16];
        std::snprintf(name, sizeof(name), "ttyv%x", n - 1);
        const struct ttyent* t = ::getttynam(name);
        return t && (t->ty_status & TTY_ON);
    }

    // Open a VT nothing uses (vt_fd_) and bring it to the front. Its number, or 0.
    int openFreeVt(int ctl) {
        int n = 0;
        if (::ioctl(ctl, VT_OPENQRY, &n) != 0 || n < 1) return 0;
        // During boot a VT can be free only because its login prompt hasn't started
        // yet. Go past the ones /etc/ttys gives one.
        while (hasLoginPrompt(n))
            if (++n > kMaxVt) return 0;
        const int fd = openVt(n);
        if (fd < 0) return 0;
        if (::ioctl(fd, VT_ACTIVATE, n) == 0) {
            // Not VT_WAITACTIVE: it waits for ever if the VT in front won't let go.
            for (int i = 0; i < 100; ++i) {
                int now = 0;
                if (::ioctl(fd, VT_GETACTIVE, &now) == 0 && now == n) {
                    vt_fd_ = fd;
                    return n;
                }
                ::usleep(10'000);
            }
        }
        std::fprintf(stderr, "xsessiond: couldn't switch to VT %d\n", n);
        ::close(fd);
        return 0;
    }

    // Take over VT n, open as vt_fd_.
    bool claimVt(int n) {
        const int fd = vt_fd_;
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
            if (home_vt_ > 0) (void)::ioctl(fd, VT_ACTIVATE, home_vt_);
            ::close(fd);
            vt_fd_ = -1;
            return false;
        }
        // Key codes are only bytes: none of them interrupts or echoes.
        if (::tcgetattr(fd, &saved_tio_) == 0) {
            tio_saved_ = true;
            struct termios raw = saved_tio_;
            ::cfmakeraw(&raw);
            (void)::tcsetattr(fd, TCSANOW, &raw);
        }
        // Graphics: the console stops drawing over the display. K_CODE: keys
        // stop reaching the tty as text (FreeBSD has no K_OFF), so nothing typed
        // into the desktop — a password — leaks into the shell on this VT.
        if (::ioctl(fd, KDSETMODE, KD_GRAPHICS) != 0) std::perror("xsessiond: KD_GRAPHICS");
        if (::ioctl(fd, KDSKBMODE, K_CODE) != 0)     std::perror("xsessiond: K_CODE");
        vt_num_ = n;
        std::fprintf(stderr, "xsessiond: took VT %d\n", n);
        return true;
    }

public:

    void restoreVt() override {
        if (!g_held.empty()) consoleOnScreen();
        if (!g_fake_vt_log.empty()) { fake_log("restore"); return; }
        if (vt_fd_ < 0) return;
        (void)::ioctl(vt_fd_, KDSKBMODE, saved_kbmode_ == K_CODE ? K_XLATE : saved_kbmode_);
        (void)::ioctl(vt_fd_, KDSETMODE, KD_TEXT);
        struct vt_mode vm{};
        vm.mode = VT_AUTO;
        (void)::ioctl(vt_fd_, VT_SETMODE, &vm);
        if (tio_saved_) (void)::tcsetattr(vt_fd_, TCSAFLUSH, &saved_tio_);
        tio_saved_ = false;
        // Back to the console the desktop was started from, if it's still in front.
        int now = 0;
        if (home_vt_ > 0 && ::ioctl(vt_fd_, VT_GETACTIVE, &now) == 0 && now == vt_num_)
            (void)::ioctl(vt_fd_, VT_ACTIVATE, home_vt_);
        home_vt_ = 0;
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
            handHeldOver();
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
    int home_vt_ = 0;              // the VT in front before ours (0: we took that one)
    struct termios saved_tio_{};
    bool tio_saved_ = false;
    int saved_kbmode_ = K_XLATE;
};

NativeSeatOps   g_seat_ops;
SeatController  g_seat{g_seat_ops};

// Whose the screen is: the seat owner's connection's user; -1 while nobody has it.
uid_t seatOwnerUid() {
    uid_t uid = static_cast<uid_t>(-1);
    gid_t gid = 0;
    const int fd = g_seat.owner();
    if (fd < 0 || ::getpeereid(fd, &uid, &gid) != 0) return static_cast<uid_t>(-1);
    return uid;
}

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
// The paths as listed, each looked up to its real file when a client connects, not
// once at start: round2's out is a link moved to each new build, and a path resolved
// at 13:14 refused the build it pointed to by evening (no VT, no input devices, a
// sign-in screen nothing could reach). The trust is the same: each path is one root
// listed, and where it leads was the listing user's to choose before as well.
static std::vector<std::string> g_allowed_compositors;   // as listed (absolute)

// Read before scrub_environment() wipes environ.
static void load_allowed_compositors() {
    const char* env = ::getenv("XSESSIOND_COMPOSITOR");
    std::string list = (env && env[0]) ? env : "/usr/local/bin/freebsdx:/usr/local/bin/xserver";
    size_t start = 0;
    while (start <= list.size()) {
        size_t colon = list.find(':', start);
        if (colon == std::string::npos) colon = list.size();
        std::string path = list.substr(start, colon - start);
        if (!path.empty() && path[0] == '/') g_allowed_compositors.push_back(std::move(path));
        start = colon + 1;
    }
}

// The compositor processes let in, by pid and start time: a running desktop stays
// let in. The paths are looked up anew for each connection (above), so switching
// round2's out to a new build refused the desktop still running the last one: its lock
// screen's password check got EPERM, and every password was "not right" (2026-12-20,
// locked from 17:30, out switched at 17:42). The trust is the same: that process was
// an allowed compositor when it came, and it's still that process.
static std::map<pid_t, timeval> g_trusted_compositors;

static bool process_started(pid_t pid, timeval& started) {
    struct kinfo_proc kp{};
    size_t len = sizeof(kp);
    int who[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    if (pid <= 0 || ::sysctl(who, 4, &kp, &len, nullptr, 0) != 0 || len != sizeof(kp)) return false;
    started = kp.ki_start;
    return true;
}

static bool peer_allowed(int fd) {
    const pid_t pid = fbx::xserver::peer::pid(fd);
    timeval started{};
    const bool known_start = process_started(pid, started);
    if (known_start) {
        const auto it = g_trusted_compositors.find(pid);
        if (it != g_trusted_compositors.end()) {
            if (it->second.tv_sec == started.tv_sec && it->second.tv_usec == started.tv_usec) return true;
            g_trusted_compositors.erase(it);   // (that pid's another process now)
        }
    }
    const std::string exe = fbx::xserver::peer::executable(fd);
    if (exe.empty()) return false;
    for (const auto& path : g_allowed_compositors) {
        char real[PATH_MAX];
        if (::realpath(path.c_str(), real) && exe == real) {
            if (known_start) {
                if (g_trusted_compositors.size() >= 64) g_trusted_compositors.clear();
                g_trusted_compositors[pid] = started;
            }
            return true;
        }
    }
    return false;
}


// ── Each person's own desktop (docs/xsessiond-design.md §17) ──
// With xsessiond_desktop="YES", xsessiond starts the sign-in screen itself, as
// the xgreeter account; a right password there starts that person's desktop as
// them (their uid, groups, login class, environment, folder), and signing out
// brings the sign-in screen back. The PAM session the sign-in opened is
// xsessiond's from then on (not the greeter's connection's) until that desktop
// ends. Both run through freebsdx-session (its log, restart on 75, software
// rendering on 76).

bool g_desktop_on = false;                    // XSESSIOND_DESKTOP=1
// Tests (XSESSIOND_DESKTOP_TEST=<folder>, with XSESSIOND_ACCOUNTS): the made-up
// accounts' passwords by crypt(3) instead of PAM, nobody's uid changed (all
// run as xsessiond's own user), headless compositors, their folders under it.
std::string g_desktop_test;
std::vector<std::string> g_desktop_test_env;  // (the test's FBX_* settings, passed on)
std::string g_session_script = "/usr/local/libexec/freebsdx-session";
constexpr const char* kGreeterAccount = "xgreeter";
// Each signed-in person's PAM session, from their sign-in until their desktop
// ends (the conversation's data pointer is the Session: it mustn't move).
struct Desk {
    Session s;
    struct pam_conv conv{conv_fn, nullptr};
};
std::map<std::string, std::unique_ptr<Desk>> g_desks;

Session* deskSession(const std::string& user) {
    const auto it = g_desks.find(user);
    return it == g_desks.end() ? nullptr : &it->second->s;
}

// The connection a desktop's compositor holds (its session is the desktop's,
// whose leader xsessiond started), or -1.
std::unordered_map<int, Session>* g_sessions_for_desks = nullptr;
int deskConnection(pid_t desk) {
    if (desk <= 1 || !g_sessions_for_desks) return -1;
    for (const auto& [cfd, s] : *g_sessions_for_desks) {
        const pid_t peer = fbx::xserver::peer::pid(cfd);
        if (peer > 0 && ::getsid(peer) == desk && !s.devices.empty()) return cfd;
    }
    return -1;
}

struct Who { std::string login, home, shell; uid_t uid = static_cast<uid_t>(-1); gid_t gid = 0; };

std::optional<Who> lookup(const std::string& login) {
    if (!g_desktop_test.empty()) {
        for (const auto& p : everyone())
            if (p.login == login) return Who{p.login, p.home, p.shell, p.uid, p.gid};
        return std::nullopt;
    }
    const passwd* pw = ::getpwnam(login.c_str());
    if (!pw) return std::nullopt;
    return Who{pw->pw_name, pw->pw_dir ? pw->pw_dir : "/", pw->pw_shell ? pw->pw_shell : "", pw->pw_uid, pw->pw_gid};
}

uid_t greeterUid() {
    const auto w = lookup(kGreeterAccount);
    return w ? w->uid : static_cast<uid_t>(-1);
}

// The desktop to run: the first listed compositor that's there.
std::string compositorPath() {
    for (const auto& c : g_allowed_compositors)
        if (::access(c.c_str(), X_OK) == 0) return c;
    return {};
}

// /var/run/xdg/<login>: theirs, 0700; made if it isn't there, never removed
// (other things of theirs keep sockets in it too). Empty if it can't be had.
std::string runtimeDirFor(const Who& w) {
    const std::string root = g_desktop_test.empty() ? "/var/run/xdg" : g_desktop_test + "/xdg";
    (void)::mkdir(root.c_str(), 0711);
    const std::string dir = runtimeDir(root, w.login);
    if (dir.empty()) return {};
    const bool made = ::mkdir(dir.c_str(), 0700) == 0;
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return {};
    if (!g_desktop_test.empty()) return dir;
    if (st.st_uid != w.uid) {
        if (!made || ::chown(dir.c_str(), w.uid, w.gid) != 0) {
            std::fprintf(stderr, "xsessiond: %s isn't %s's\n", dir.c_str(), w.login.c_str());
            return {};
        }
    }
    return dir;
}

// Start freebsdx-session as `w`, in a session of its own. Its pid, or -1.
pid_t spawnAs(const Who& w, bool greeter, const std::vector<std::string>& pam_env) {
    const std::string compositor = compositorPath();
    const std::string dir = runtimeDirFor(w);
    if (compositor.empty() || dir.empty()) {
        std::fprintf(stderr, "xsessiond: no %s to start\n", compositor.empty() ? "desktop program" : "runtime folder");
        return -1;
    }
    const bool test = !g_desktop_test.empty();
    std::vector<std::string> env = desktopEnvironment(w.login, w.home, w.shell, dir, pam_env);
    if (!g_console_screen.empty()) env.push_back(std::string(fbx::xserver::kConsoleScreenEnv) + "=" + g_console_screen);
    if (test) {
        env.push_back("PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/bin");
        for (const auto& kv : g_desktop_test_env) env.push_back(kv);
    }
    std::vector<std::string> args{"freebsdx-session", compositor};
    if (test) args.push_back("--headless");
    args.push_back(greeter ? "--sign-in-only" : "--session");
    std::vector<char*> argv, envp;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    for (auto& kv : env) envp.push_back(kv.data());
    envp.push_back(nullptr);

    // A stop that comes at once waits until the child can take it: before that our own
    // handler, still the child's, would swallow it, and the screen would outlive us.
    sigset_t all, before;
    sigfillset(&all);
    ::sigprocmask(SIG_SETMASK, &all, &before);
    const pid_t pid = ::fork();
    if (pid != 0) {
        const int e = errno;
        ::sigprocmask(SIG_SETMASK, &before, nullptr);
        if (pid < 0) { errno = e; std::perror("xsessiond: fork"); return -1; }
        return pid;
    }
    // The child: what xsessiond changed for itself, put back; then the person.
    ::setsid();
    for (int sig : {SIGPIPE, SIGIO, SIGUSR1, SIGUSR2, SIGTERM, SIGINT, SIGCHLD}) ::signal(sig, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    if (const int nul = ::open("/dev/null", O_RDWR); nul >= 0) { ::dup2(nul, STDIN_FILENO); if (nul > 2) ::close(nul); }
    ::closefrom(3);
    environ = envp.data();
    if (!test) {
        const passwd* pw = ::getpwnam(w.login.c_str());
        // uid, gid, groups, login class (limits, umask, PATH, locale, its environment), setlogin.
        if (!pw || ::setusercontext(nullptr, pw, pw->pw_uid, LOGIN_SETALL) != 0 || (::getuid() == 0 && pw->pw_uid != 0))
            ::_exit(126);
    }
    if (::chdir(w.home.c_str()) != 0) (void)!::chdir("/");
    ::execv(g_session_script.c_str(), argv.data());
    ::_exit(127);
}

// Every process still in the session `sid` led: asked to end (the desktop's apps
// are in process groups of their own, but not in sessions of their own).
void endSessionProcesses(pid_t sid) {
    if (sid <= 1) return;
    // Only just started, it has no group of its own yet: then itself, but only while it is
    // still our child (not reaped), or its number may be somebody else's by now.
    siginfo_t si{};
    if (::killpg(sid, SIGTERM) != 0 && errno == ESRCH &&
        ::waitid(P_PID, static_cast<id_t>(sid), &si, WEXITED | WNOHANG | WNOWAIT) == 0)
        (void)::kill(sid, SIGTERM);
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
    size_t len = 0;
    if (::sysctl(mib, 3, nullptr, &len, nullptr, 0) != 0 || len == 0) return;
    std::vector<kinfo_proc> procs(len / sizeof(kinfo_proc) + 16);
    len = procs.size() * sizeof(kinfo_proc);
    if (::sysctl(mib, 3, procs.data(), &len, nullptr, 0) != 0) return;
    procs.resize(len / sizeof(kinfo_proc));
    for (const auto& kp : procs)
        if (kp.ki_sid == sid && kp.ki_pid != sid && kp.ki_pid > 1) (void)::kill(kp.ki_pid, SIGTERM);
}

class RealDesktopOps final : public DesktopOps {
public:
    pid_t startGreeter() override {
        const auto w = lookup(kGreeterAccount);
        if (!w) { std::fprintf(stderr, "xsessiond: no %s account (the package makes it)\n", kGreeterAccount); return -1; }
        const pid_t pid = spawnAs(*w, true, {});
        if (pid > 0) std::fprintf(stderr, "xsessiond: the sign-in screen started (pid %d)\n", static_cast<int>(pid));
        return pid;
    }

    pid_t startDesktop(const std::string& user) override {
        const auto w = lookup(user);
        if (!w || w->uid == 0) { std::fprintf(stderr, "xsessiond: no desktop for %s\n", user.c_str()); return -1; }
        std::vector<std::string> pam_env;
        Session* desk = deskSession(user);
        if (!desk) return -1;
        if (g_desktop_test.empty()) {
            if (!desk->pamh) return -1;
            (void)pam_setcred(desk->pamh, PAM_ESTABLISH_CRED);
            if (pam_open_session(desk->pamh, 0) != PAM_SUCCESS) {
                pam_setcred(desk->pamh, PAM_DELETE_CRED);
                std::fprintf(stderr, "xsessiond: PAM wouldn't open %s's session\n", user.c_str());
                return -1;
            }
            desk->open = true;
            if (char** list = pam_getenvlist(desk->pamh)) {
                for (char** e = list; *e; ++e) { pam_env.emplace_back(*e); std::free(*e); }
                std::free(list);
            }
        }
        const pid_t pid = spawnAs(*w, false, pam_env);
        if (pid < 0) return -1;
        desk->leader = pid;
        if (g_desktop_test.empty()) utmpx_login(*desk);
        std::fprintf(stderr, "xsessiond: %s's desktop started (pid %d)\n", user.c_str(), static_cast<int>(pid));
        return pid;
    }

    void endDesktop(const std::string& user) override {
        if (Session* desk = deskSession(user)) {
            session_close(*desk);                  // (utmpx out, PAM session closed)
            if (desk->pamh) pam_end(desk->pamh, PAM_SUCCESS);
            g_desks.erase(user);
        }
        std::fprintf(stderr, "xsessiond: %s's desktop ended\n", user.c_str());
    }

    // Switch user: the desktop in front (its compositor's seat connection) behind.
    bool toBehind(const std::string& user, pid_t pid) override {
        const int fd = deskConnection(pid);
        if (fd < 0 || fd != g_seat.owner()) return false;
        if (g_seat.sendBehind(fd, now_ms()) != 1) return false;
        revokeMedia();                             // (its phones and cameras)
        std::fprintf(stderr, "xsessiond: %s's desktop went behind\n", user.c_str());
        return true;
    }

    void endGroup(pid_t pid) override { endSessionProcesses(pid); }

    void gaveUp(const std::string& why) override {
        std::fprintf(stderr, "xsessiond: not starting it again: %s. The text console is left to "
                             "sign in on (Ctrl+Alt+F1); `service xsessiond restart` tries again\n", why.c_str());
    }
};

RealDesktopOps g_desktop_ops;
DesktopController g_desktop{g_desktop_ops};

// Collect the sign-in screen's or a desktop's process when it has ended.
void reapDesktop() {
    for (const pid_t pid : g_desktop.pids()) {
        int st = 0;
        if (::waitpid(pid, &st, WNOHANG) != pid) continue;
        const bool failed = !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        if (WIFSIGNALED(st)) std::fprintf(stderr, "xsessiond: pid %d ended by signal %d\n", static_cast<int>(pid), WTERMSIG(st));
        g_desktop.exited(pid, failed, now_ms());
    }
}

// The seat's side of switching user, each loop pass: the sign-in screen once
// the desktop sent behind has gone; the desktop picked there once the sign-in
// screen has.
void switchingUser() {
    if (g_desktop.state() == DesktopController::State::WaitingForSeat && g_seat.vacant())
        g_desktop.seatFree(now_ms());
    const std::string& due = g_desktop.frontDue();
    if (due.empty() || g_seat.owner() >= 0) return;
    const std::string who = due;
    const int fd = deskConnection(g_desktop.pidOf(who));
    const bool ok = fd >= 0 && g_seat.bringFront(fd, now_ms()) == 1;
    if (ok) {
        if (!g_held.empty()) g_held_until = now_ms() + kHeldAfterMs;   // (it repaints at once)
        // Its owner's password was right at the sign-in screen: it may unlock.
        ReplyHeader h{};
        h.magic = kMagic; h.version = kVersion;
        h.reply = static_cast<uint16_t>(Reply::SeatFront); h.serial = kPushSerial; h.result = 0;
        (void)::send(fd, &h, sizeof(h), MSG_NOSIGNAL | MSG_EOR);
        std::fprintf(stderr, "xsessiond: %s's desktop came back in front\n", who.c_str());
    } else {
        std::fprintf(stderr, "xsessiond: %s's desktop couldn't come back in front\n", who.c_str());
    }
    g_desktop.frontDone(ok, now_ms());
}

// The sign-in screen's connection (the xgreeter account's).
bool fromSignIn(int fd) {
    uid_t uid = static_cast<uid_t>(-1);
    gid_t gid = 0;
    return ::getpeereid(fd, &uid, &gid) == 0 && uid != static_cast<uid_t>(-1) && uid == greeterUid();
}

// Is this caller in the desktop in front (or the sign-in screen, when that is)?
// Power actions come only from there: one left behind mustn't put the
// computer to sleep under someone else.
bool inFront(int fd) {
    if (!g_desktop_on) return true;
    const pid_t front = g_desktop.pid();
    const pid_t peer = fbx::xserver::peer::pid(fd);
    return front > 0 && peer > 0 && ::getsid(peer) == front;
}

// Anyone signed in but the caller's own desktop?
bool othersSignedIn(int fd) {
    const pid_t peer = fbx::xserver::peer::pid(fd);
    const pid_t sid = peer > 0 ? ::getsid(peer) : -1;
    for (const auto& u : g_desktop.users())
        if (g_desktop.pidOf(u) != sid) return true;
    return false;
}

// The lowest xsessN line no signed-in desktop has.
void pickLine(Session& s) {
    for (int n = 0; n < 64; ++n) {
        char line[8];
        std::snprintf(line, sizeof(line), "xsess%d", n);
        bool taken = false;
        for (const auto& [u, d] : g_desks) taken = taken || std::strcmp(d->s.ut_line, line) == 0;
        if (!taken) { std::memcpy(s.ut_line, line, sizeof(line)); return; }
    }
}

// LaunchSession: from the sign-in screen (the xgreeter account's), after a right
// password on this connection. The PAM handle moves to g_desk.
int32_t launchSession(int fd, Session& s) {
    if (!g_desktop_on) return -ENOSYS;
    if (!fromSignIn(fd)) return -EPERM;
    if (!s.authed || s.user.empty() || (g_desktop_test.empty() && !s.pamh)) return -EACCES;
    const auto w = lookup(s.user);
    if (!w || w->uid == 0) return -EPERM;                 // (never root's desktop)
    if (g_desktop.has(s.user)) return -EEXIST;            // (theirs is behind: SwitchTo)
    if (g_desktop.full()) return -EUSERS;
    if (!g_desktop.launch(s.user, now_ms())) return -EBUSY;
    auto desk = std::make_unique<Desk>();
    desk->s.user = s.user;
    desk->s.authed = true;
    desk->s.pamh = s.pamh;
    pickLine(desk->s);
    s.pamh = nullptr;
    s.authed = false;
    if (desk->s.pamh) {
        desk->conv.appdata_ptr = &desk->s;             // (the connection's Session goes with it)
        (void)pam_set_item(desk->s.pamh, PAM_CONV, &desk->conv);
    }
    std::fprintf(stderr, "xsessiond: signed in: %s\n", desk->s.user.c_str());
    g_desks[desk->s.user] = std::move(desk);
    return 1;
}

// SwitchTo: from the sign-in screen, a right password for someone whose desktop
// is behind. Their PAM session is the one they signed in with; this one ends.
int32_t switchToDesktop(int fd, Session& s) {
    if (!g_desktop_on) return -ENOSYS;
    if (!fromSignIn(fd)) return -EPERM;
    if (!s.authed || s.user.empty()) return -EACCES;
    if (!g_desktop.has(s.user)) return -ESRCH;
    if (!g_desktop.switchTo(s.user, now_ms())) return -EBUSY;
    if (s.pamh) { pam_end(s.pamh, PAM_SUCCESS); s.pamh = nullptr; }
    s.authed = false;
    std::fprintf(stderr, "xsessiond: switching to %s's desktop\n", s.user.c_str());
    return 1;
}

// ShowSignIn: "Switch user" from the desktop in front, on its seat connection.
int32_t showSignIn(int fd) {
    if (!g_desktop_on) return -ENOSYS;
    const std::string& front = g_desktop.user();
    if (front.empty() || fd != g_seat.owner() || deskConnection(g_desktop.pidOf(front)) != fd) return -EPERM;
    return g_desktop.showSignIn(front, now_ms()) ? 1 : -EAGAIN;
}

// AuthenticatePin: a PIN tried for `user` (none: may one be tried now?). Right, the connection
// is that person's as after Authenticate; with PAM, its account is checked (pam_acct_mgmt: a
// locked or expired one stays out) and a handle kept for StartSession, no password asked.
int32_t pinTry(Session& s, const std::string& user, const std::string& pin) {
    namespace pn = fbx::xserver::pin;
    if (!pn::fitLogin(user)) return pn::answer({pn::May::NotSet, 0});
    // A password just given in Settings (beside): counted before the question is answered.
    for (int i = 0; g_beside_pid > 0 && i < 100; ++i) {
        reapBeside();
        if (g_beside_pid > 0) ::usleep(10000);
    }
    int32_t err = 0;
    const auto kept = pn::of(readOwn(pinsFile(), 65536, err), user);
    pn::Gate& gate = g_pins.of(user);
    const time_t now = ::time(nullptr);
    const pn::Verdict v = gate.ask(kept.has_value(), now);
    if (v.may != pn::May::Yes || pin.empty()) return pn::answer(v, kept ? kept->digits : 0);
    bool ok = pn::matches(pin, kept->hash);
    if (ok && g_accounts_test.empty()) {
        if (s.pamh) { pam_end(s.pamh, PAM_SUCCESS); s.pamh = nullptr; s.authed = false; }
        struct pam_conv conv{conv_fn, &s};
        ok = pam_start("freebsdx", user.c_str(), &conv, &s.pamh) == PAM_SUCCESS;
        const int ret = ok ? pam_acct_mgmt(s.pamh, 0) : PAM_SYSTEM_ERR;
        if (ok && ret != PAM_SUCCESS) { pam_end(s.pamh, ret); s.pamh = nullptr; ok = false; }
        if (!ok) {
            std::fprintf(stderr, "xsessiond: %s's PIN was right but the account may not sign in\n", user.c_str());
            return pn::answer({pn::May::NotSet, 0});            // (not counted as a wrong one)
        }
    }
    gate.tried(ok, now);
    if (ok) {
        s.user = user;
        s.authed = true;
        return pn::kRight;
    }
    std::fprintf(stderr, "xsessiond: a wrong PIN for %s (%u in a row)\n", user.c_str(), gate.wrong());
    const pn::Verdict after = gate.ask(true, now);
    return after.may == pn::May::Yes ? pn::kWrong : pn::answer(after);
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
                   kCapActivation | kCapVt);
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
        bool ok = false;
        if (g_accounts_test.empty()) {
            ok = !user.empty() && session_authenticate(s, user, pass);
            if (ok) g_pins.of(user).passwordGiven(::time(nullptr));
        }
        else if (!user.empty() && passwordRight(user, pass)) {   // (tests: crypt(3), made-up accounts)
            s.user = user;
            s.authed = ok = true;
        }
        // Scrub the secret from our scratch buffer promptly.
        std::memset(pass.data(), 0, pass.size());
        send_reply(fd, hdr.serial, Reply::AuthResult, ok ? 1 : 0);
        break;
    }

    case Opcode::AuthenticatePin: {
        if (hdr.field1_len > kMaxField || hdr.field2_len > kMaxField ||
            sizeof(RequestHeader) + static_cast<size_t>(hdr.field1_len) + hdr.field2_len > n) {
            send_reply(fd, hdr.serial, Reply::Error, -EINVAL);
            break;
        }
        const unsigned char* p = buf + sizeof(RequestHeader);
        const std::string user(reinterpret_cast<const char*>(p), hdr.field1_len);
        std::string pin(reinterpret_cast<const char*>(p + hdr.field1_len), hdr.field2_len);
        const int32_t r = pinTry(s, user, pin);
        ::explicit_bzero(pin.data(), pin.size());
        send_reply(fd, hdr.serial, Reply::AuthResult, r);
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

    case Opcode::LaunchSession:
        send_reply(fd, hdr.serial, Reply::SessionResult, launchSession(fd, s));
        break;

    case Opcode::SwitchTo:
        send_reply(fd, hdr.serial, Reply::SessionResult, switchToDesktop(fd, s));
        break;

    case Opcode::ShowSignIn:
        send_reply(fd, hdr.serial, Reply::SeatResult, showSignIn(fd));
        break;

    case Opcode::Others: {
        if (!g_desktop_on) { send_reply(fd, hdr.serial, Reply::SeatResult, -ENOSYS); break; }
        const pid_t peer = fbx::xserver::peer::pid(fd);
        const pid_t sid = peer > 0 ? ::getsid(peer) : -1;
        int mine = 0, others = 0;
        for (const auto& u : g_desktop.users()) ++(g_desktop.pidOf(u) == sid ? mine : others);
        send_reply(fd, hdr.serial, Reply::SeatResult, mine ? others : -EPERM);
        break;
    }

    case Opcode::Sessions: {
        // Who's signed in is the sign-in screen's to know, nobody else's.
        if (!g_desktop_on || !fromSignIn(fd)) { send_reply(fd, hdr.serial, Reply::Error, -EPERM); break; }
        std::string names;
        for (const auto& u : g_desktop.users()) names += u + "\n";
        if (names.size() > kMaxField) names.resize(kMaxField);
        ReplyHeader h{};
        h.magic = kMagic; h.version = kVersion;
        h.reply = static_cast<uint16_t>(Reply::Sessions); h.serial = hdr.serial;
        h.result = static_cast<int32_t>(names.size());
        std::string out(reinterpret_cast<const char*>(&h), sizeof(h));
        out += names;
        (void)::send(fd, out.data(), out.size(), MSG_NOSIGNAL | MSG_EOR);
        break;
    }

    case Opcode::EndSession:
        session_close(s);
        send_reply(fd, hdr.serial, Reply::SessionResult, 1);
        break;

    case Opcode::HoldScreen: {
        // (The seat's fake console, in tests, has no desktops of ours to follow.)
        const auto st = g_desktop.state();
        const bool follows = !g_fake_vt_log.empty() || st == DesktopController::State::HandingOver ||
                             st == DesktopController::State::Desktop;
        int32_t res = -EINVAL;
        if (!follows) res = -ENOSYS;
        else if (hdr.field1_len <= kMaxField && sizeof(RequestHeader) + hdr.field1_len <= n) {
            std::string screen(reinterpret_cast<const char*>(buf + sizeof(RequestHeader)), hdr.field1_len);
            if (parseConsoleScreens(screen)) {
                res = g_seat.hold(fd, now_ms());
                if (res == 1) g_console_screen = std::move(screen);
            }
        }
        send_reply(fd, hdr.serial, Reply::SeatResult, res);
        break;
    }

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
        if (!g_held.empty()) {
            int err = 0;
            const std::string rp = device_resolve(path, err);
            if (!rp.empty() && device_kind(rp) == 'd') handHeldOver();
        }
        char kind = '?';
        int dfd = device_open(path, kind);
        if (dfd < 0) {                             // negative errno, no fd
            send_reply(fd, hdr.serial, Reply::Device, dfd);
            break;
        }
        int id = s.next_dev++;
        s.devices[id] = dfd;
        s.kinds[id] = kind;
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
        // The compositor has quiesced the GPU: the switch away can go ahead.
        // No reply — this only unblocks the daemon-side disable handshake.
        g_seat.onDisableAck(fd);
        break;

    case Opcode::TakeSeat:
        send_reply(fd, hdr.serial, Reply::SeatResult, g_seat.take(fd));
        if (!g_held.empty() && g_seat.owner() == fd && g_held_until == 0) g_held_until = now_ms() + kHeldAfterMs;
        break;

    case Opcode::SwitchVt: {
        int32_t res = -EINVAL;
        if (hdr.field1_len == sizeof(uint32_t) &&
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
        {   // Several desktops (switching user): the machine is the front one's to run.
            using namespace fbx::xserver::privops;
            const bool power = verb == kPowerSuspend || verb == kPowerOff || verb == kPowerRestart || verb == kPowerProfile;
            if (power && !inFront(fd)) {
                std::fprintf(stderr, "xsessiond: %s refused: not from the desktop in front\n", verb.c_str());
                send_reply(fd, hdr.serial, Reply::PrivilegedResult, -EPERM);
                break;
            }
            if ((verb == kPowerOff || verb == kPowerRestart) && othersSignedIn(fd) && !isAdministrator(peer_uid)) {
                std::fprintf(stderr, "xsessiond: %s refused: others are signed in, and uid %d isn't an administrator\n",
                             verb.c_str(), static_cast<int>(peer_uid));
                send_reply(fd, hdr.serial, Reply::PrivilegedResult, -ENEEDAUTH);
                break;
            }
        }
        if (const auto what = fbx::xserver::privops::needsAdministrator(verb);
            !what.empty() && !isAdministrator(peer_uid)) {
            std::fprintf(stderr, "xsessiond: %s refused: uid %d isn't an administrator (only one can %.*s)\n",
                         verb.c_str(), static_cast<int>(peer_uid), static_cast<int>(what.size()), what.data());
            send_reply(fd, hdr.serial, Reply::PrivilegedResult, -ENEEDAUTH);
            break;
        }
        if (verb == fbx::xserver::privops::kUsbEject) {
            runBeside(fd, hdr.serial, [&] { return ejectUsb(arg, peer_uid); });
            break;
        }
        {   // What may take long: a disk, a name to look up, a snapshot of a busy pool, a service.
            using namespace fbx::xserver::privops;
            if (verb.starts_with("account.")) {   // pw, PAM, a wrong password's wait
                if (const struct passwd* pw = ::getpwuid(peer_uid); pw && pw->pw_name) g_beside_next = pw->pw_name;
                runBeside(fd, hdr.serial, [&] { return accountOp(verb, arg, peer_uid); });
                ::explicit_bzero(arg.data(), arg.size());   // (a password, maybe: the process beside has its own)
                break;
            }
            if (verb == kFirstPerson) {
                runBeside(fd, hdr.serial, [&] { return firstPerson(arg, peer_uid); });
                ::explicit_bzero(arg.data(), arg.size());
                break;
            }
            if (verb == kPrinterAdd) {
                runBeside(fd, hdr.serial, [&] { return addPrinter(arg); });
                break;
            }
            if (verb == kPrinterRemove) {
                runBeside(fd, hdr.serial, [&] { return removePrinter(arg); });
                break;
            }
            if (verb == kDiskPassword) {          // (a second or more for each try, by design)
                runBeside(fd, hdr.serial, [&] { return diskPassword(arg); });
                ::explicit_bzero(arg.data(), arg.size());
                break;
            }
            if (verb == kRecoveryLook || verb == kRecoveryDisk || verb == kRecoveryUnlock) {   // a pool brought in; a password, a wrong one's wait
                if (g_recovery.running()) send_reply(fd, hdr.serial, Reply::PrivilegedResult, -EBUSY);
                else runBeside(fd, hdr.serial, [&]() -> int32_t {
                    const int32_t rc = verb == kRecoveryLook ? g_recovery.ask("look", {}) : g_recovery.ask(verb == kRecoveryDisk ? "disk" : "unlock", arg);
                    ::explicit_bzero(arg.data(), arg.size());   // (this process's own copy)
                    return rc <= 0 ? rc : rc == 3 ? -EBUSY : rc != 1 ? -EIO : verb == kRecoveryLook ? -ENOENT : -EACCES;
                });
                ::explicit_bzero(arg.data(), arg.size());
                break;
            }
            if (verb.starts_with("modem.")) {      // (an address can take half a minute to come)
                runBeside(fd, hdr.serial, [&] { return perform_privileged(verb, arg, peer_uid); });
                ::explicit_bzero(arg.data(), arg.size());   // (a SIM's PIN, an APN's password)
                break;
            }
            if (verb == kDiskMount || verb == kDiskUnmount || verb == kDiskFormat || verb == kDiskErase || verb == kDiskName || verb == kVpnUp || verb == kVpnDown || verb == kZfsSnapshot ||
                verb == kServiceStart || verb == kServiceStop || verb == kBeActivate || verb == kBeDestroy || verb == kJailRemove || verb == kKmodUnload) {
                runBeside(fd, hdr.serial, [&] { return perform_privileged(verb, arg, peer_uid); });
                break;
            }
        }
        send_reply(fd, hdr.serial, Reply::PrivilegedResult, perform_privileged(verb, arg, peer_uid));
        if (fbx::xserver::privops::carriesPassword(verb) || verb == fbx::xserver::privops::kWifiSave || verb == fbx::xserver::privops::kVpnImport) {   // a network's key
            ::explicit_bzero(arg.data(), arg.size());
        }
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

// The live USB stick says it is one (packaging/make-live.sh writes this), and so does the
// recovery partition (the installer). An installed system never has either, whatever its
// rc.conf says.
static const char* g_live_mark = "/etc/freebsdx-live";

// xsessiond_autologin (XSESSIOND_AUTOLOGIN; root's to set): the desktop of the live
// stick's own person at start, with no password asked. Only on the live stick, or Recovery
// (which asks for an administrator's before it does anything), only for
// "live", and their account must be one that may sign in (PAM's account rules: not
// locked or expired). False: the sign-in screen instead.
static bool signInUnasked(const std::string& user) {
    if (!fbx::xserver::systemMarked(g_live_mark, ::geteuid()) && !fbx::xserver::systemMarked(fbx::xserver::kRecoveryMark)) {   // (root's; a test's own)
        std::fprintf(stderr, "xsessiond: xsessiond_autologin: this isn't the live stick\n");
        return false;
    }
    const auto w = lookup(user);
    if (user != "live" || !w || w->uid == 0) {
        std::fprintf(stderr, "xsessiond: xsessiond_autologin: no desktop for \"%s\"\n", user.c_str());
        return false;
    }
    auto desk = std::make_unique<Desk>();
    desk->s.user = w->login;
    desk->conv.appdata_ptr = &desk->s;
    if (g_desktop_test.empty()) {
        int ret = pam_start("freebsdx", w->login.c_str(), &desk->conv, &desk->s.pamh);
        if (ret == PAM_SUCCESS) ret = pam_acct_mgmt(desk->s.pamh, 0);
        if (ret != PAM_SUCCESS) {
            if (desk->s.pamh) pam_end(desk->s.pamh, ret);
            std::fprintf(stderr, "xsessiond: xsessiond_autologin: %s may not sign in\n", user.c_str());
            return false;
        }
    }
    desk->s.authed = true;
    pickLine(desk->s);
    std::fprintf(stderr, "xsessiond: signed in without a password (xsessiond_autologin): %s\n", w->login.c_str());
    g_desks[w->login] = std::move(desk);
    return true;
}

int main() {
    // Before syslogd, at a start by rc: its lines wait, with their times (early_log.h).
    fbx::xserver::early_log::start();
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
    // Test mode for the native seat: log VT actions instead of doing them.
    if (const char* p = ::getenv("XSESSIOND_FAKE_VT"); p && p[0] == '/') g_fake_vt_log = p;
    if (const char* p = ::getenv("XSESSIOND_UPDATE_HELPER"); p && p[0] == '/') {
        g_update_helper = p;
        g_update_helper_strict = false;
    }
    if (const char* p = ::getenv("XSESSIOND_INSTALL_HELPER"); p && p[0] == '/') {
        g_install.path = p;
        g_install.status = g_install.path + ".status";
        if (const char* st = ::getenv("XSESSIOND_INSTALL_STATUS"); st && st[0] == '/') g_install.status = st;
        g_install.test = true;
    }
    if (const char* p = ::getenv("XSESSIOND_RECOVERY_HELPER"); p && p[0] == '/') {
        g_recovery.path = p;
        g_recovery.status = g_recovery.path + ".status";
        if (const char* st = ::getenv("XSESSIOND_RECOVERY_STATUS"); st && st[0] == '/') g_recovery.status = st;
        g_recovery.test = true;
    }
    if (const char* p = ::getenv("XSESSIOND_VPN_DIR"); p && p[0] == '/') g_vpn_dir = g_vpn_run = p;
    if (const char* p = ::getenv("XSESSIOND_WIFI_CONF"); p && p[0] == '/') g_wifi_conf = p;
    if (const char* p = ::getenv("XSESSIOND_MODEM_TOOLS"); p && p[0] == '/') g_modem_tools = p;
    if (const char* p = ::getenv("XSESSIOND_SHUTDOWN"); p && p[0] == '/') g_shutdown = p;
    if (const char* p = ::getenv("XSESSIOND_SERVICE"); p && p[0] == '/') g_service = p;
    if (const char* p = ::getenv("XSESSIOND_ACCOUNTS"); p && p[0] == '/') g_accounts_test = p;   // (tests: made-up accounts)   // (tests: never the real one)
    if (const char* p = ::getenv("XSESSIOND_DESKTOP"); p && std::strcmp(p, "1") == 0) g_desktop_on = true;
    if (const char* p = ::getenv("XSESSIOND_DESKTOP_TEST"); p && p[0] == '/' && !g_accounts_test.empty()) {
        g_desktop_test = p;
        g_desktop_on = true;
        if (const char* m = ::getenv("XSESSIOND_LIVE_MARK"); m && m[0] == '/') g_live_mark = ::strdup(m);
        for (char** e = environ; e && *e; ++e)
            if (std::strncmp(*e, "FBX_", 4) == 0) g_desktop_test_env.emplace_back(*e);
        g_desktop_test_env.push_back("XSESSIOND_SOCK=" + path);   // (this one, never the computer's)
    }
    if (const char* p = ::getenv("XSESSIOND_SESSION_SCRIPT"); p && p[0] == '/') g_session_script = p;
    if (const char* p = ::getenv("XSESSIOND_DESKTOPS"); p && *p) {   // (how many at once; 1: no switching)
        char* end = nullptr;
        const long n = std::strtol(p, &end, 10);
        if (end && *end == '\0' && n >= 1 && n <= 16) g_desktop.setMaxDesktops(static_cast<int>(n));
    }
    std::string autologin;
    if (const char* p = ::getenv("XSESSIOND_AUTOLOGIN"); p) autologin = p;
    // Folders shared with other computers (SMB): port 445 while something is shared, each
    // connection its own xsmbd as the folders' owner. (Tests: their own files, port and server,
    // on this computer's own addresses only.)
    fbx::xserver::sharing::Listener::Paths sharing_paths;
    if (const char* p = ::getenv("XSESSIOND_SHARING"); p && p[0] == '/') {
        sharing_paths.sharing = p;
        sharing_paths.loopback = true;
        if (const char* w = ::getenv("XSESSIOND_SHARING_PASSWORDS"); w && w[0] == '/') sharing_paths.passwords = w;
        if (const char* x = ::getenv("XSESSIOND_XSMBD"); x && x[0] == '/') sharing_paths.server = x;
        if (const char* n = ::getenv("XSESSIOND_SHARING_PORT"); n) sharing_paths.port = static_cast<uint16_t>(std::atoi(n));
        // (Announced only if a test names its own xannounce, which then answers on 127.0.0.1
        // alone: mDNS on XSESSIOND_MDNS_PORT, WS-Discovery on the next port, its HTTP on the one
        // after, LLMNR on the one after that.)
        sharing_paths.announcer.clear();
        if (const char* m = ::getenv("XSESSIOND_XANNOUNCE"); m && m[0] == '/') sharing_paths.announcer = m;
        if (const char* n = ::getenv("XSESSIOND_MDNS_PORT"); n) {
            sharing_paths.mdns_port = static_cast<uint16_t>(std::atoi(n));
            sharing_paths.wsd_port = static_cast<uint16_t>(sharing_paths.mdns_port + 1);
            sharing_paths.http_port = static_cast<uint16_t>(sharing_paths.mdns_port + 2);
            sharing_paths.llmnr_port = static_cast<uint16_t>(sharing_paths.mdns_port + 3);
            sharing_paths.netbios_port = static_cast<uint16_t>(sharing_paths.mdns_port + 4);
        }
    }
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
        ::sigaction(SIGHUP, &sa, nullptr);
        // The sign-in screen and desktops it starts (§17) are collected in the loop.
        sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
        ::sigaction(SIGCHLD, &sa, nullptr);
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
    // (When the start's screen came, for a boot's timings: kept until syslogd is up, early_log.h.)
    std::fprintf(stderr, "xsessiond: started%s\n", g_desktop_on ? "; the sign-in screen next" : "");
    if (g_desktop_on && !autologin.empty() && signInUnasked(autologin)) g_desktop.startSignedIn(autologin, now_ms());
    else if (g_desktop_on) g_desktop.start(now_ms());

    // (Logins as the sharing passwords are kept: this daemon's accounts, made-up ones in tests.)
    sharing_paths.login = [](uid_t uid) {
        const auto all = everyone();
        const acc::Person* p = acc::byUid(all, uid);
        return p ? p->login : std::string();
    };
    fbx::xserver::sharing::Listener sharing(sharing_paths);
    g_sharing = &sharing;
    if (const int e = sharing.reload())
        std::fprintf(stderr, "xsessiond: sharing: port %u: %s\n", static_cast<unsigned>(sharing_paths.port), std::strerror(e));

    // fd → per-connection Session. unordered_map keeps element *addresses* stable
    // across insert/rehash, which matters: session_authenticate() stashes
    // &Session as PAM's conv appdata, so the node must not move under it.
    std::unordered_map<int, Session> sessions;
    g_sessions = &sessions;   // NativeSeatOps reaches the owner's devices through it
    g_sessions_for_desks = &sessions;

    // Close a connection: PAM/session teardown (utmpx logout, close leased
    // devices), drop from the map, close the fd.
    auto drop = [&](int fd) {
        if (auto it = sessions.find(fd); it != sessions.end()) {
            if (g_seat.holding(fd)) keepScreen(it->second);
            session_teardown(it->second);          // devices closed first...
            sessions.erase(it);
        }
        if (fd == g_seat.owner()) revokeMedia();   // (the phones and cameras it was given)
        g_seat.onDisconnect(fd);                   // ...then the console back
        ::close(fd);
    };

    // Layout of pfds each pass: [0] = listen fd; [1] = the VT-signal pipe;
    // then one entry per connection, from first_conn on.
    constexpr size_t first_conn = 2;

    std::vector<struct pollfd> pfds;
    for (;;) {
        pfds.clear();
        pfds.push_back(pollfd{ lfd, POLLIN, 0 });
        pfds.push_back(pollfd{ g_sig_pipe[0], POLLIN, 0 });
        for (const auto& [cfd, s] : sessions) pfds.push_back(pollfd{ cfd, POLLIN, 0 });
        const size_t conns_end = pfds.size();
        for (const int fd : sharing.fds()) pfds.push_back(pollfd{ fd, POLLIN, 0 });

        // Sleep until something happens — or until a switch away that's
        // waiting for the compositor's DisableAck runs out of patience.
        int timeout = g_seat.pollTimeoutMs(now_ms());
        if (const int64_t due = g_desktop.due(); due >= 0) {
            const int wait = static_cast<int>(std::max<int64_t>(0, due - now_ms()));
            timeout = timeout < 0 ? wait : std::min(timeout, wait);
        }
        if (g_held_until > 0) {
            const int wait = static_cast<int>(std::max<int64_t>(0, g_held_until - now_ms()));
            timeout = timeout < 0 ? wait : std::min(timeout, wait);
        }
        if (::poll(pfds.data(), pfds.size(), timeout) < 0) {
            if (errno == EINTR) continue;
            std::perror("xsessiond: poll");
            continue;
        }

        (void)updateRunning();   // (collects it when it has ended)
        (void)g_install.running();
        (void)g_recovery.running();

        // VT switch signals, in the order they came.
        bool stopping = false;
        if (pfds[1].revents & POLLIN) {
            char sig[16];
            ssize_t k;
            while ((k = ::read(g_sig_pipe[0], sig, sizeof(sig))) > 0)
                for (ssize_t j = 0; j < k; ++j) {
                    if (sig[j] == 'R')      g_seat.onReleaseRequest(now_ms());
                    else if (sig[j] == 'A') g_seat.onAcquire();
                    else if (sig[j] == 'C') {}            // (reapDesktop, below)
                    else if (sig[j] == 'H') {
                        if (const int e = sharing.reload()) std::fprintf(stderr, "xsessiond: sharing: %s\n", std::strerror(e));
                    }
                    else                    stopping = true;
                }
        }
        reapDesktop();
        reapBeside();
        sharing.reap();
        g_desktop.tick(now_ms());
        if (stopping) {
            // End every session (PAM, utmpx logout, our device copies — the
            // compositor keeps its own), then give the console back. A running
            // compositor notices the closed socket and grabs the keyboard itself.
            std::fprintf(stderr, "xsessiond: stopping\n");
            g_desktop.stop();                          // (the desktop's session closed)
            for (auto& [cfd, s] : sessions) { session_teardown(s); ::close(cfd); }
            sessions.clear();
            g_seat.shutdown();
            sharing.close();
            sharing.stopAll();
            ::unlink(path.c_str());
            return 0;
        }
        g_seat.onTick(now_ms());
        switchingUser();
        if (g_held_until > 0 && now_ms() >= g_held_until) dropHeld();   // (the next one has drawn)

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
        // fd and the signal pipe, handled above. A connection accepted
        // this pass isn't in the snapshot — it waits for the next poll, fine.
        for (size_t i = conns_end; i < pfds.size(); ++i)
            if (pfds[i].revents & POLLIN) sharing.accept(pfds[i].fd);

        for (size_t i = first_conn; i < conns_end; ++i) {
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
            ::explicit_bzero(buf, sizeof(buf));         // a password, or a network's key
        }
        // What this pass's messages and closed connections freed (an ack, the
        // sign-in screen gone): acted on now, not at the next wake-up.
        switchingUser();
    }
}
