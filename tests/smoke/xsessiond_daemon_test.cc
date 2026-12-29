// Smoke test for the xsessiond daemon — spawns the real built binary on a
// scratch socket and drives the real client code against it. Self-contained: it
// fork+execs xsessiond (path passed as argv[1] by meson), points it at a temp
// socket + temp device-allowlist prefix, runs the checks, then tears it down.
//
// As an unprivileged uid PAM can't read the shadow DB and can't open a PAM
// session / write utmpx, so positive auth and a successful StartSession are NOT
// exercised here — what this verifies is the wire protocol, capability
// advertisement, single-process multiplexing (concurrent connections), the
// reject/gating paths, and device brokering incl. the SCM_RIGHTS fd round-trip.
// The positive PAM path is the live-seat tier (scripts/xsessiond-verify.sh).
//
// Plain exit-code test (0 = pass); no gtest, since it orchestrates a subprocess.

#include <sys/sysctl.h>
#include <climits>
#include "xserver/auth_helper.h"
#include "xserver/priv_broker.h"
#include "xserver/xsessiond_device.h"
#include "xserver/xsessiond_session.h"
#include "xserver/xsessiond_protocol.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <vector>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace fbx::xserver;
using namespace fbx::xserver::xsessiond;

namespace {

int   g_fails = 0;
pid_t g_daemon = -1;
std::string g_sock;
std::string g_devdir;
std::string g_vtlog;

// The fake-VT log as lines (the daemon appends one per VT/device action).
std::vector<std::string> vt_log() {
    std::vector<std::string> out;
    std::ifstream f(g_vtlog);
    for (std::string l; std::getline(f, l);) out.push_back(l);
    return out;
}

int count_line(const std::string& want) {
    int n = 0;
    for (const auto& l : vt_log()) n += (l == want);
    return n;
}

// Wait up to ms for `want` to appear at least `times` times in the log.
bool wait_line(const std::string& want, int times, int ms) {
    for (int waited = 0; waited <= ms; waited += 10) {
        if (count_line(want) >= times) return true;
        struct timespec ts{0, 10 * 1000 * 1000}; ::nanosleep(&ts, nullptr);
    }
    return false;
}

// Wait up to ms for fd to become readable.
bool wait_readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, ms) == 1;
}

int64_t mono_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void check(const char* what, bool ok) {
    std::printf("  %-46s %s\n", what, ok ? "[OK]" : "[FAIL]");
    if (!ok) ++g_fails;
}

void cleanup() {
    if (g_daemon > 0) { ::kill(g_daemon, SIGTERM); ::waitpid(g_daemon, nullptr, 0); }
    if (!g_sock.empty())   ::unlink(g_sock.c_str());
    if (!g_vtlog.empty())  ::unlink(g_vtlog.c_str());
}

int connect_sock() {
    int fd = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) return -1;
    sockaddr_un a{}; a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, g_sock.c_str(), sizeof(a.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return -1; }
    return fd;
}

// One request datagram (header + optional field1), one reply; returns result or
// a sentinel on any error.
int32_t roundtrip(Opcode op, Reply expect, uint32_t f1len, const void* f1) {
    int fd = connect_sock();
    if (fd < 0) return -1000;
    RequestHeader h{}; h.magic = kMagic; h.version = kVersion;
    h.opcode = static_cast<uint16_t>(op); h.serial = 7; h.field1_len = f1len;
    std::string msg(reinterpret_cast<const char*>(&h), sizeof(h));
    if (f1len) msg.append(static_cast<const char*>(f1), f1len);
    ::send(fd, msg.data(), msg.size(), 0);
    ReplyHeader r{};
    ssize_t n = ::recv(fd, &r, sizeof(r), 0);
    ::close(fd);
    if (n != static_cast<ssize_t>(sizeof(r)) || r.reply != static_cast<uint16_t>(expect))
        return -1000;
    return r.result;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <path-to-xsessiond>\n", argv[0]); return 2; }
    const char* daemon_path = argv[1];

    // Temp socket (short path) + device-allowlist prefix with a scratch file.
    char sock[64], dir[64];
    std::snprintf(sock, sizeof(sock), "/tmp/fbxsessiond_%d.sock", static_cast<int>(getpid()));
    std::snprintf(dir,  sizeof(dir),  "/tmp/fbxsessiond_dev_%d/", static_cast<int>(getpid()));
    g_sock = sock; g_devdir = dir;
    ::mkdir(dir, 0700);
    std::string devfile = g_devdir + "brokered.dat";
    { int f = ::open(devfile.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600); if (f >= 0) ::close(f); }

    ::setenv(kSocketPathEnv, sock, 1);
    // The daemon serves only the compositor: name this test as it, by a link (as round2's
    // out is) that leads nowhere yet when the daemon starts, and to this test once it's up.
    // (It looked the paths up as it started, and refused the build the link was moved to.)
    char self[PATH_MAX] = {};
    {
        size_t len = sizeof(self) - 1;
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
        if (::sysctl(mib, 4, self, &len, nullptr, 0) != 0) self[0] = '\0';
    }
    const std::string link = std::string(dir) + "compositor";
    const auto point = [&](const char* to) {
        const std::string tmp = link + ".new";
        ::unlink(tmp.c_str());
        return ::symlink(to, tmp.c_str()) == 0 && ::rename(tmp.c_str(), link.c_str()) == 0;
    };
    (void)point("/nonexistent/freebsdx");
    ::setenv("XSESSIOND_COMPOSITOR", link.c_str(), 1);
    ::setenv("XSESSIOND_DEV_PREFIX", dir, 1);
    // An updater that says what it was asked and takes its time.
    const std::string helper = std::string(dir) + "/updater";
    { std::ofstream h(helper); h << "#!/bin/sh\necho \"$1 $#\" >> " << dir << "/updates\nsleep 1\n"; }
    ::chmod(helper.c_str(), 0755);
    ::setenv("XSESSIOND_UPDATE_HELPER", helper.c_str(), 1);
    // Somebody's saved Wi-Fi networks.
    const std::string wifi = std::string(dir) + "/wpa.conf";
    { std::ofstream h(wifi); h << "ctrl_interface=/var/run/wpa_supplicant\n"
                                  "network={\n\tssid=\"Home\"\n\tpsk=\"secret one\"\n}\n"
                                  "network={\n\tssid=\"Cafe\"\n\tkey_mgmt=NONE\n}\n"; }
    ::chmod(wifi.c_str(), 0600);
    ::setenv("XSESSIOND_WIFI_CONF", wifi.c_str(), 1);
    // VPN configurations: one put there by hand, one with a command in it.
    const std::string vpn = std::string(dir) + "/vpn";
    ::mkdir(vpn.c_str(), 0700);
    const std::string vpn_conf = "[Interface]\nPrivateKey=YAnz5TF+lXXJte14tji3zlMNq+hd2rYUIgJBgB3fBmk=\nAddress=10.0.0.2/24\n"
                                 "[Peer]\nPublicKey=xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=\nAllowedIPs=10.0.0.0/24\n";
    { std::ofstream f(vpn + "/mine.conf"); f << vpn_conf; }
    { std::ofstream f(vpn + "/bad.conf"); f << "[Interface]\nPostUp=touch " << dir << "/ran\n" << vpn_conf.substr(12); }
    ::setenv("XSESSIOND_VPN_DIR", vpn.c_str(), 1);
    // Stands in for /sbin/shutdown, and only writes down how it was called.
    const std::string down = g_devdir + "shutdown.sh";
    { std::ofstream f(down); f << "#!/bin/sh\necho \"$@\" >> " << g_devdir << "down\n"; }
    ::chmod(down.c_str(), 0700);
    ::setenv("XSESSIOND_SHUTDOWN", down.c_str(), 1);
    // And for service(8): slow, and says whether it was left the helper's connection (3).
    const std::string service = g_devdir + "service.sh";
    { std::ofstream f(service); f << "#!/bin/sh\nk=nothing\n{ true >&3; } 2>/dev/null && k=3\necho \"$@ $k\" >> " << g_devdir << "services\nsleep 1\n"; }
    ::chmod(service.c_str(), 0700);
    ::setenv("XSESSIOND_SERVICE", service.c_str(), 1);
    // Made-up accounts (#37): sam (this test's uid, an administrator) and nobody else.
    const std::string accts = g_devdir + "accounts", sam_home = accts + "/sam";
    ::mkdir(accts.c_str(), 0700);
    ::mkdir((accts + "/etc").c_str(), 0700);
    ::mkdir(sam_home.c_str(), 0700);
    ::mkdir((sam_home + "/.config").c_str(), 0700);
    ::mkdir((sam_home + "/.config/freebsd-x").c_str(), 0700);
    const std::string sam_uid = std::to_string(::getuid());
    {
        const char* hash = ::crypt("old-secret", "$6$madeupsalt$");
        std::ofstream m(accts + "/etc/master.passwd");
        m << "root:*:0:0::0:0:Charlie &:/root:/bin/sh\n"
          << "sam:" << (hash ? hash : "*") << ":" << sam_uid << ":" << sam_uid << "::0:0:Sam Lee:" << sam_home << ":/bin/sh\n";
        std::ofstream g(accts + "/etc/group");
        g << "wheel:*:0:root,sam\nvideo:*:44:\nsam:*:" << sam_uid << ":\n";
    }
    ::chmod((accts + "/etc/master.passwd").c_str(), 0600);
    {
        const std::string mk = "/usr/sbin/pwd_mkdb -d " + accts + "/etc -p " + accts + "/etc/master.passwd";
        check("made-up accounts made", std::system(mk.c_str()) == 0);
    }
    ::setenv("XSESSIOND_ACCOUNTS", accts.c_str(), 1);
    // Native seat in test mode: VT actions are logged, the console untouched.
    g_vtlog = std::string("/tmp/fbxsessiond_vt_") + std::to_string(getpid()) + ".log";
    ::unlink(g_vtlog.c_str());
    ::setenv("XSESSIOND_FAKE_VT", g_vtlog.c_str(), 1);
    // Stand-ins for a DRM node and an input node (kind is taken from the name).
    const std::string cardfile  = g_devdir + "card0";
    const std::string eventfile = g_devdir + "event0";
    for (const auto& f : {cardfile, eventfile}) {
        int fd = ::open(f.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd >= 0) ::close(fd);
    }
    std::atexit(cleanup);

    // Spawn the daemon.
    g_daemon = ::fork();
    if (g_daemon == 0) {
        ::execl(daemon_path, daemon_path, static_cast<char*>(nullptr));
        std::perror("execl xsessiond");
        _exit(127);
    }
    if (g_daemon < 0) { std::perror("fork"); return 2; }

    // Wait up to ~3s for the socket to appear.
    bool up = false;
    for (int i = 0; i < 300; ++i) {
        struct stat st{};
        if (::stat(sock, &st) == 0 && S_ISSOCK(st.st_mode)) { up = true; break; }
        struct timespec ts{0, 10 * 1000 * 1000}; ::nanosleep(&ts, nullptr);
    }
    if (!up) { std::fprintf(stderr, "daemon did not come up on %s\n", sock); return 1; }

    std::printf("== xsessiond smoke (daemon pid %d) ==\n", static_cast<int>(g_daemon));

    // --- Who it serves: the listed link, wherever it leads at each connection -------------
    check("the link moved to this test", point(self));
    check("served once the link leads to it (-EINVAL, not -EPERM)", runPrivilegedOp("update.install", "bash") == -EINVAL);
    check("the link moved to another program", point("/bin/sh"));
    // A compositor it has served stays served: round2's out moved to a new build mustn't
    // shut out the desktop still running (its lock screen took no password, 2026-12-20).
    check("the process served before still is", runPrivilegedOp("update.install", "bash") == -EINVAL);
    // Another process of the same program, new since: by the path, which leads elsewhere.
    // (Refused, it answers Error, not a result: to a client, the broker is unreachable.)
    const auto from_new_process = [] {
        const pid_t child = ::fork();
        if (child == 0) ::_exit(runPrivilegedOp("update.install", "bash") == kBrokerUnreachable ? 0 : 1);
        int status = 0;
        return child > 0 && ::waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) == 0 : false;
    };
    check("a new process of it is refused", from_new_process());
    check("the link moved back", point(self));
    check("and a new one served again", !from_new_process());

    // --- Protocol + capabilities ------------------------------------------------
    const int want_caps = kCapAuthenticate | kCapSession | kCapDevice | kCapPrivileged |
                          kCapActivation | kCapVt;
    int32_t caps = roundtrip(Opcode::Hello, Reply::Welcome, 0, nullptr);
    check("Hello advertises auth|session|device|priv|activation|vt", caps == want_caps);

    // (This daemon has no desktops of its own to count.)
    check("others signed in: asked on its own connection (-ENOSYS)", othersSignedInViaXsessiond() == -ENOSYS);

    // --- Single-process multiplexing: N concurrent connections ------------------
    {
        constexpr int N = 4;
        int fds[N];
        bool ok = true;
        for (int i = 0; i < N; ++i) fds[i] = connect_sock();
        for (int i = 0; i < N; ++i) {
            RequestHeader h{}; h.magic = kMagic; h.version = kVersion;
            h.opcode = static_cast<uint16_t>(Opcode::Hello); h.serial = 100 + i;
            if (fds[i] < 0 || ::send(fds[i], &h, sizeof(h), 0) != static_cast<ssize_t>(sizeof(h)))
                ok = false;
        }
        for (int i = 0; i < N; ++i) {
            ReplyHeader r{};
            ssize_t n = fds[i] >= 0 ? ::recv(fds[i], &r, sizeof(r), 0) : -1;
            if (n != static_cast<ssize_t>(sizeof(r)) ||
                r.serial != static_cast<uint32_t>(100 + i) || r.result != want_caps)
                ok = false;
            if (fds[i] >= 0) ::close(fds[i]);
        }
        check("4 concurrent connections each answered", ok);
    }

    // --- Privilege broker: the daemon refuses an unknown verb via validateOp ----
    {
        const char* verb = "definitely.not.allowed";
        int32_t res = roundtrip(Opcode::RunPrivilegedOp, Reply::PrivilegedResult,
                                static_cast<uint32_t>(std::strlen(verb)), verb);
        check("RunPrivilegedOp(unknown verb) refused (-EINVAL)", res == -EINVAL);
    }

    // --- Updates: started beside the daemon, one at a time, nothing passed on ----
    {
        const int64_t t0 = mono_ms();
        check("update.check starts", runPrivilegedOp("update.check", "1") == 0);
        check("a second one waits its turn (-EBUSY)", runPrivilegedOp("update.install", "1") == -EBUSY);
        check("the daemon doesn't wait for it", mono_ms() - t0 < 700);
        check("update.install with a package name refused", runPrivilegedOp("update.install", "bash") == -EINVAL);
        struct timespec ts{1, 500 * 1000 * 1000}; ::nanosleep(&ts, nullptr);
        check("and then it can", runPrivilegedOp("update.install", "1") == 0);
        check("no restart while it installs (-EBUSY)", runPrivilegedOp("power.restart", "1") == -EBUSY);
        check("...nor power off", runPrivilegedOp("power.off", "1") == -EBUSY);
        ts = {0, 300 * 1000 * 1000}; ::nanosleep(&ts, nullptr);
        std::ifstream f(g_devdir + "/updates");
        std::stringstream got; got << f.rdbuf();
        check("the updater got its one word", got.str() == "check 1\ninstall 1\n");
    }

    // --- A slow service: beside the daemon, which goes on answering ------------------
    {
        const int64_t t0 = mono_ms();
        const pid_t child = ::fork();
        if (child == 0) ::_exit(runPrivilegedOp("service.start", "made_up") == 0 ? 0 : 1);
        struct timespec ts{0, 300 * 1000 * 1000}; ::nanosleep(&ts, nullptr);
        const int32_t caps_now = roundtrip(Opcode::Hello, Reply::Welcome, 0, nullptr);
        check("the daemon answers while a service starts", caps_now == want_caps && mono_ms() - t0 < 900);
        check("another slow one waits its turn (-EAGAIN)", runPrivilegedOp("service.stop", "made_up") == -EAGAIN);
        int status = 0;
        check("the service started", ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        check("not before it had", mono_ms() - t0 >= 1000);
        check("and then it can be stopped", runPrivilegedOp("service.stop", "made_up") == 0);
        std::ifstream f(g_devdir + "services");
        std::stringstream got; got << f.rdbuf();
        check("asked as it should be, and given no connection", got.str() == "made_up start nothing\nmade_up stop nothing\n");
    }

    // --- VPN configurations, disks, the power profile, snapshots --------------------
    // (Never anything that could change the machine this runs on, even as root.)
    {
        struct stat st{};
        check("vpn.import", runPrivilegedOp("vpn.import", "wg-test\n" + vpn_conf) == 0);
        check("kept for root alone", ::stat((vpn + "/wg-test.conf").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        check("one added here is replaced", runPrivilegedOp("vpn.import", "wg-test\n" + vpn_conf) == 0);
        check("one put there by hand isn't (-EEXIST)", runPrivilegedOp("vpn.import", "mine\n" + vpn_conf) == -EEXIST);
        check("one with a command is refused", runPrivilegedOp("vpn.import", "x\n[Interface]\nPostUp=id\n" + vpn_conf.substr(12)) == -EINVAL);
        check("a name that is a path is refused", runPrivilegedOp("vpn.import", "../x\n" + vpn_conf) == -EINVAL);
        check("vpn.up of one with a command is refused (-EPERM)", runPrivilegedOp("vpn.up", "bad") == -EPERM);
        check("and it didn't run", ::stat((std::string(dir) + "/ran").c_str(), &st) != 0);
        check("vpn.up of none (-ENOENT)", runPrivilegedOp("vpn.up", "absent") == -ENOENT);
        check("vpn.down of one not brought up here (-ENODEV)", runPrivilegedOp("vpn.down", "mine") == -ENODEV);
        check("disk.mount of no such disk (-ENODEV)", runPrivilegedOp("disk.mount", "zz99s1") == -ENODEV);
        check("disk.format of no such disk (-ENODEV)", runPrivilegedOp("disk.format", "zz99s1:ufs:") == -ENODEV);
        check("...as XTFS neither", runPrivilegedOp("disk.format", "zz99s1:xtfs:Stick") == -ENODEV);
        check("disk.erase of no such disk (-ENODEV)", runPrivilegedOp("disk.erase", "zz99:fat32:") == -ENODEV);
        check("disk.erase by path refused", runPrivilegedOp("disk.erase", "/dev/zz99:fat32:") == -EINVAL);
        bool each = true;
        for (int i = 0; i < 10; ++i) each = each && runPrivilegedOp("disk.mount", "zz99s1") == -ENODEV;
        check("one right after another is answered too", each);
        check("disk.name of no such disk (-ENODEV)", runPrivilegedOp("disk.name", "zz99s1") == -ENODEV);
        check("disk.name by path refused", runPrivilegedOp("disk.name", "../etc/passwd") == -EINVAL);
        check("disk.mount by path refused", runPrivilegedOp("disk.mount", "/dev/zz99s1") == -EINVAL);
        check("an unknown power profile refused", runPrivilegedOp("power.profile", "turbo") == -EINVAL);
        check("zfs.snapshot of a named dataset refused", runPrivilegedOp("zfs.snapshot", "zroot") == -EINVAL);
    }

    // --- Power off and restart ----------------------------------------------------
    {
        struct timespec ts{1, 500 * 1000 * 1000}; ::nanosleep(&ts, nullptr);   // (the updater ends)
        check("power.restart", runPrivilegedOp("power.restart", "1") == 0);
        check("power.off", runPrivilegedOp("power.off", "1") == 0);
        check("power.off with anything else refused", runPrivilegedOp("power.off", "now") == -EINVAL);
        std::ifstream f(g_devdir + "down");
        std::stringstream got; got << f.rdbuf();
        check("each asked for what it says", got.str() == "-r now\n-p now\n");
    }

    // --- Accounts (#37), on the made-up ones ---------------------------------------
    // (Only where this runs as a person would: root, or a system uid, is no "sam".)
    if (::getuid() >= 1000 && ::getuid() <= 65533) {
        auto file = [&](const std::string& p) { std::ifstream f(p); std::stringstream s; s << f.rdbuf(); return s.str(); };
        auto line = [&](const std::string& login) {
            std::istringstream in(file(accts + "/etc/master.passwd"));
            for (std::string l; std::getline(in, l);) if (l.rfind(login + ":", 0) == 0) return l;
            return std::string{};
        };
        auto hashOf = [&](const std::string& login) {
            const std::string l = line(login);
            const auto a = l.find(':'), b = l.find(':', a + 1);
            return a == std::string::npos || b == std::string::npos ? std::string{} : l.substr(a + 1, b - a - 1);
        };
        auto passwordIs = [&](const std::string& login, const char* pw) {
            const std::string h = hashOf(login);
            const char* c = h.empty() ? nullptr : ::crypt(pw, h.c_str());
            return c && h == c;
        };
        struct stat st{};
        check("a wrong current password (-EACCES)", runPrivilegedOp("account.password", "wrong\nnew-secret") == -EACCES);
        check("...and nothing changed", passwordIs("sam", "old-secret"));
        check("account.password", runPrivilegedOp("account.password", "old-secret\nnew-secret") == 0);
        check("...it's the new one now", passwordIs("sam", "new-secret") && !passwordIs("sam", "old-secret"));
        // (After the passwords: run as a person, not root, pw(8) reads the files without their
        // hashes, and so writes "*" for one when it changes the name. As root it keeps it.)
        check("account.name", runPrivilegedOp("account.name", "Sam Q Lee") == 0);
        check("...is kept", line("sam").find(":Sam Q Lee:") != std::string::npos);
        check("a name with ':' refused", runPrivilegedOp("account.name", "Sam:x") == -EINVAL);
        check("account.add", runPrivilegedOp("account.add", "alex:0:Alex Kim\nalex-secret") == 0);
        check("...with their password and name", passwordIs("alex", "alex-secret") && line("alex").find(":Alex Kim:") != std::string::npos);
        check("...and a home folder", ::stat((accts + "/home/alex").c_str(), &st) == 0 && S_ISDIR(st.st_mode));
        check("...not an administrator", file(accts + "/etc/group").find("wheel:*:0:root,sam\n") != std::string::npos);
        check("one already there (-EEXIST)", runPrivilegedOp("account.add", "alex:0:Alex\nx") == -EEXIST);
        check("a system name refused", runPrivilegedOp("account.add", "root:1:Root\nx") == -EINVAL);
        check("an administrator added", runPrivilegedOp("account.add", "jo:1:Jo\njo-secret") == 0);
        check("...is one", file(accts + "/etc/group").find("wheel:*:0:root,sam,jo") != std::string::npos);
        check("...each in video (the GPU)", file(accts + "/etc/group").find("video:*:44:alex,jo") != std::string::npos);
        const std::string pic = sam_home + "/.config/freebsd-x/account-picture";
        check("account.picture with none chosen (-ENOENT)", runPrivilegedOp("account.picture", "1") == -ENOENT);
        { std::ofstream f(pic); f << "not a picture at all"; }
        check("not a picture (-EFTYPE)", runPrivilegedOp("account.picture", "1") == -EFTYPE);
        ::unlink(pic.c_str());
        ::symlink((accts + "/etc/master.passwd").c_str(), pic.c_str());
        check("a link to another file refused", runPrivilegedOp("account.picture", "1") == -ENOENT);
        ::unlink(pic.c_str());
        { std::ofstream f(pic, std::ios::binary); f << "\x89PNG\r\n\x1a\n and the rest"; }
        check("account.picture", runPrivilegedOp("account.picture", "1") == 0);
        check("...where the sign-in screen reads it", ::stat((accts + "/faces/sam").c_str(), &st) == 0 && (st.st_mode & 0777) == 0644);
        check("account.picture none", runPrivilegedOp("account.picture", "0") == 0 && ::stat((accts + "/faces/sam").c_str(), &st) != 0);
        check("removing oneself refused (-EBUSY)", runPrivilegedOp("account.remove", "sam:1") == -EBUSY);
        check("removing no one (-ENOENT)", runPrivilegedOp("account.remove", "nobody9:0") == -ENOENT);
        check("account.remove, their files too", runPrivilegedOp("account.remove", "alex:1") == 0);
        check("...gone, and their home", line("alex").empty() && ::stat((accts + "/home/alex").c_str(), &st) != 0);
        check("account.remove, their files kept", runPrivilegedOp("account.remove", "jo:0") == 0);
        check("...gone, their home kept", line("jo").empty() && ::stat((accts + "/home/jo").c_str(), &st) == 0);
        { std::ofstream g(accts + "/etc/group"); g << "wheel:*:0:root\nsam:*:" << sam_uid << ":\n"; }
        check("not an administrator: adding refused (-ENEEDAUTH)", runPrivilegedOp("account.add", "kim:0:Kim\nx") == -ENEEDAUTH);
        check("...nor anyone added", line("kim").empty());
        check("...nor updates installed", runPrivilegedOp("update.install", "1") == -ENEEDAUTH);
        check("...nor the firewall turned off", runPrivilegedOp("firewall.enable", "0") == -ENEEDAUTH);
        check("...but shutting down is theirs", runPrivilegedOp("power.off", "1") == 0);
        check("...and their own name", runPrivilegedOp("account.name", "Sam Lee") == 0);
    }

    // --- Saved Wi-Fi networks and USB drives -------------------------------------
    {
        auto file = [&] { std::ifstream f(wifi); std::stringstream s; s << f.rdbuf(); return s.str(); };
        check("wifi.autoconnect off", runPrivilegedOp("wifi.autoconnect", "0:486f6d65") == 0);   // Home
        check("...is in the file, and nothing else changed",
              file() == "ctrl_interface=/var/run/wpa_supplicant\n"
                        "network={\n\tssid=\"Home\"\n\tpsk=\"secret one\"\n\tdisabled=1\n}\n"
                        "network={\n\tssid=\"Cafe\"\n\tkey_mgmt=NONE\n}\n");
        check("wifi.forget", runPrivilegedOp("wifi.forget", "43616665") == 0);                   // Cafe
        const std::string key(64, 'b');
        check("wifi.save", runPrivilegedOp("wifi.save", "4e6577:" + key) == 0);                  // New
        check("...is in the file", file().ends_with("network={\n\tssid=4e6577\n\tpsk=" + key + "\n}\n"));
        check("...not an open one in place of one with a password", runPrivilegedOp("wifi.save", "4e6577:") == -EEXIST);
        check("...nor a key that isn't one", runPrivilegedOp("wifi.save", "4e6577:secret") == -EINVAL);
        check("...and forgotten again", runPrivilegedOp("wifi.forget", "4e6577") == 0);
        check("...one network is gone, the other isn't",
              file() == "ctrl_interface=/var/run/wpa_supplicant\n"
                        "network={\n\tssid=\"Home\"\n\tpsk=\"secret one\"\n\tdisabled=1\n}\n");
        struct stat st{};
        check("the passwords stay root's alone", ::stat(wifi.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        check("a network that isn't there: -ENOENT", runPrivilegedOp("wifi.forget", "43616665") == -ENOENT);
        check("a name that isn't hex is refused", runPrivilegedOp("wifi.forget", "Home") == -EINVAL);
        // (No drive is at this address. The refusals for real ones: usb_eject_test.)
        check("usb.eject of nothing: -ENODEV", runPrivilegedOp("usb.eject", "250.120") == -ENODEV);
        check("usb.eject of a disk by name is refused", runPrivilegedOp("usb.eject", "da0") == -EINVAL);
        check("the daemon goes on serving", roundtrip(Opcode::Hello, Reply::Welcome, 0, nullptr) == want_caps);
    }

    // --- Session gating + auth reject -------------------------------------------
    uint32_t pid = static_cast<uint32_t>(getpid());
    check("StartSession without auth is refused",
          roundtrip(Opcode::StartSession, Reply::SessionResult, sizeof(pid), &pid) == 0);
    check("authViaXsessiond(bad user) rejected",
          authViaXsessiond("no_such_user_zzq", "definitely-wrong") == 0);
    check("XsessiondSession::open(bad user) is nullptr",
          XsessiondSession::open("no_such_user_zzq", "wrong", getpid()) == nullptr);

    // --- Device brokering via the real ISeatManager client ----------------------
    {
        auto mgr = XsessiondDeviceManager::create();
        check("XsessiondDeviceManager::create (caps ok)", mgr.has_value());
        if (mgr) {
            auto dev = (*mgr)->openDevice(devfile);
            check("openDevice returns a device + fd",
                  dev.has_value() && dev->fd_.get() >= 0);
            if (dev) {
                const char* marker = "xsessiond-scm-rights";
                ssize_t w = ::write(dev->fd_.get(), marker, std::strlen(marker));
                check("write() through the brokered fd", w == (ssize_t)std::strlen(marker));
                char rb[64] = {};
                int rf = ::open(devfile.c_str(), O_RDONLY);
                ssize_t r = rf >= 0 ? ::read(rf, rb, sizeof(rb) - 1) : -1;
                if (rf >= 0) ::close(rf);
                check("bytes land in the underlying file",
                      r == w && std::strcmp(rb, marker) == 0);
                check("device id is valid (>0)", dev->device_id_ > 0);
                (void)dev->fd_.release();   // closeDevice() closes it (ISeatManager contract)
                check("closeDevice(id) succeeds", (*mgr)->closeDevice(dev->device_id_).has_value());
                check("closeDevice(unknown id) refused", !(*mgr)->closeDevice(dev->device_id_).has_value());
            }
            check("openDevice(out-of-allowlist) refused",
                  !(*mgr)->openDevice("/etc/master.passwd").has_value());
        }
    }

    // --- Seat-activation push events (phase 2b) ---------------------------------
    // Drive SeatDisable/SeatEnable over a socketpair (no daemon needed): one end
    // is adopted by a XsessiondDeviceManager, the other plays the daemon relaying a
    // VT switch. Verifies dispatch() invokes the handlers and — critically — that
    // the DisableAck goes out only *after* the disable handler has run.
    {
        int sp[2];
        bool ok = ::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0;
        check("socketpair for activation test", ok);
        if (ok) {
            auto mgr = XsessiondDeviceManager::adopt(sp[0]);   // takes sp[0]
            int seq = 0, disable_at = -1, enable_at = -1;
            bool disabled_before_ack = false;
            mgr->setActivationHandlers(
                [&] { disable_at = ++seq; },
                [&] { enable_at  = ++seq; });

            auto push = [&](Reply which) {
                ReplyHeader h{}; h.magic = kMagic; h.version = kVersion;
                h.reply = static_cast<uint16_t>(which); h.serial = kPushSerial;
                h.result = 0;
                ::send(sp[1], &h, sizeof(h), 0);
            };

            push(Reply::SeatDisable);
            auto d1 = mgr->dispatch();
            check("dispatch(SeatDisable) ok", d1.has_value());
            check("on_disable handler fired", disable_at == 1);

            // The daemon end must now see a DisableAck request.
            RequestHeader req{};
            ssize_t rn = ::recv(sp[1], &req, sizeof(req), MSG_DONTWAIT);
            bool got_ack = rn == (ssize_t)sizeof(req) && req.magic == kMagic &&
                           req.opcode == static_cast<uint16_t>(Opcode::DisableAck);
            check("DisableAck sent back to daemon", got_ack);
            disabled_before_ack = got_ack && disable_at == 1;
            check("handler ran before ack (ordering)", disabled_before_ack);

            push(Reply::SeatEnable);
            auto d2 = mgr->dispatch();
            check("dispatch(SeatEnable) ok", d2.has_value());
            check("on_enable handler fired", enable_at == 2);

            // Peer close is surfaced as an error so the loop can react.
            ::close(sp[1]);
            check("dispatch() reports lost daemon on peer close",
                  !mgr->dispatch().has_value());
        }
    }

    // --- An xsessiond that predates TakeSeat --------------------------------------
    // Native VT is the compositor's default, so an older daemon must read as
    // "not taken" (the compositor then keeps its own keyboard grab), not hang
    // or fail. Such a daemon answers an unknown opcode with Error(-ENOSYS).
    {
        int sp[2];
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0) {
            auto mgr = XsessiondDeviceManager::adopt(sp[0]);
            ReplyHeader err{}; err.magic = kMagic; err.version = kVersion;
            err.reply = static_cast<uint16_t>(Reply::Error); err.serial = 4;
            err.result = -ENOSYS;
            ::send(sp[1], &err, sizeof(err), MSG_EOR);   // queued ahead of the request
            check("older daemon: TakeSeat reads as not taken", !mgr->takeSeat());
            ::close(sp[1]);
        } else {
            check("older daemon: socketpair", false);
        }
    }

    // --- Native seat: xsessiond owns the VT (fake console, real handshake) -------
    // The kernel's release/acquire requests are SIGUSR1/SIGUSR2 to the daemon;
    // here the test sends them. Each VT/device action lands in the fake-VT log.
    {
        std::printf("  -- native seat --\n");
        auto mgr_res = XsessiondDeviceManager::create();
        check("seat: broker connection", mgr_res.has_value());
        if (mgr_res) {
            auto& mgr = *mgr_res;
            int disables = 0, enables = 0;
            mgr->setActivationHandlers([&] { ++disables; }, [&] { ++enables; });

            check("seat: TakeSeat succeeds", mgr->takeSeat());
            check("seat: daemon claimed the VT", count_line("take") == 1);
            check("seat: TakeSeat again by the owner is fine", mgr->takeSeat());
            check("seat: TakeSeat from another connection is -EBUSY",
                  roundtrip(Opcode::TakeSeat, Reply::SeatResult, 0, nullptr) == -EBUSY);
            uint32_t vt3 = 3;
            check("seat: SwitchVt from another connection is -EPERM",
                  roundtrip(Opcode::SwitchVt, Reply::SeatResult, sizeof(vt3), &vt3) == -EPERM);
            check("seat: OpenDevice from another connection is -EBUSY",
                  roundtrip(Opcode::OpenDevice, Reply::Device,
                            static_cast<uint32_t>(eventfile.size()), eventfile.data()) == -EBUSY);

            auto card = mgr->openDevice(cardfile);
            auto ev   = mgr->openDevice(eventfile);
            check("seat: owner opens a DRM node and an input node", card && ev);
            const int card_id = card ? card->device_id_ : -1;
            const int ev_id   = ev ? ev->device_id_ : -1;

            check("seat: SwitchVt(3) by the owner", mgr->switchVt(3).has_value());
            check("seat: daemon activated VT 3", count_line("activate 3") == 1);
            check("seat: SwitchVt(0) refused", !mgr->switchVt(0).has_value());

            // Switch away, compositor answers: SeatDisable → ack → master
            // dropped, input revoked, release allowed (well before the timeout).
            const int64_t t0 = mono_ms();
            ::kill(g_daemon, SIGUSR1);
            check("seat: SeatDisable pushed on release",
                  wait_readable(mgr->getFd(), 2000) && mgr->dispatch().has_value() && disables == 1);
            check("seat: release allowed after the ack", wait_line("release", 1, 1500));
            check("seat: ... promptly (not the 2s timeout)", mono_ms() - t0 < 1500);
            check("seat: DRM master dropped before release",
                  count_line("drop-master " + std::to_string(card_id)) == 1);
            check("seat: input revoked before release",
                  count_line("revoke " + std::to_string(ev_id)) == 1);
            {
                auto log = vt_log();
                auto at = [&](const std::string& l) {
                    for (size_t i = 0; i < log.size(); ++i) if (log[i] == l) return static_cast<int>(i);
                    return -1;
                };
                check("seat: order is drop/revoke, then release",
                      at("drop-master " + std::to_string(card_id)) < at("release") &&
                      at("revoke " + std::to_string(ev_id)) < at("release"));
            }
            check("seat: no device opens while switched away",
                  !mgr->openDevice(eventfile).has_value());

            // Switch back: acquire acked, master back, SeatEnable pushed.
            ::kill(g_daemon, SIGUSR2);
            check("seat: SeatEnable pushed on acquire",
                  wait_readable(mgr->getFd(), 2000) && mgr->dispatch().has_value() && enables == 1);
            check("seat: acquire acknowledged", count_line("acquire") == 1);
            check("seat: DRM master taken back",
                  count_line("set-master " + std::to_string(card_id)) == 1);
            // The revoked input lease is gone; the compositor closes its side
            // (as libinput_suspend would have) and reopens.
            if (ev) (void)ev->fd_.release();
            check("seat: closing the revoked input lease is fine",
                  !ev || mgr->closeDevice(ev_id).has_value());
            auto ev2 = mgr->openDevice(eventfile);
            check("seat: input reopens after switching back", ev2.has_value());

            // A compositor that never acks: the switch goes ahead after ~2s.
            const int64_t t1 = mono_ms();
            ::kill(g_daemon, SIGUSR1);
            check("seat: unanswered release still happens", wait_line("release", 2, 4000));
            const int64_t waited = mono_ms() - t1;
            check("seat: ... after the ack timeout (~2s)", waited >= 1800 && waited < 4000);
            (void)mgr->dispatch();   // the late SeatDisable; its ack is now moot
            ::kill(g_daemon, SIGUSR2);
            check("seat: back again after the forced release",
                  wait_readable(mgr->getFd(), 2000) && mgr->dispatch().has_value() && enables == 2);

            if (card) (void)card->fd_.release();
            if (ev2)  (void)ev2->fd_.release();
        }
        // The owner going away (exit or crash) gives the console back.
        mgr_res = std::unexpected(std::make_error_code(std::errc::io_error));
        check("seat: console restored when the owner disconnects", wait_line("restore", 1, 2000));

        // And the seat is free for the next compositor.
        auto next = XsessiondDeviceManager::create();
        check("seat: the next compositor can take the seat", next && (*next)->takeSeat());
        check("seat: ... and the VT is claimed again", count_line("take") == 2);

        // Handing the screen over (HoldScreen): the VT stays taken in between.
        check("hold: nonsense is refused", next && !(*next)->holdScreen("nonsense"));
        auto shown = next ? (*next)->openDevice(cardfile) : std::unexpected(std::make_error_code(std::errc::io_error));
        check("hold: the owner asks for it", next && (*next)->holdScreen("21.23.97.0.0.;"));
        next = std::unexpected(std::make_error_code(std::errc::io_error));
        auto after = XsessiondDeviceManager::create();
        check("hold: the next compositor takes the seat", after && (*after)->takeSeat());
        check("hold: no console in between", count_line("restore") == 1 && count_line("take") == 2);
        check("hold: ... and it opens the display", after && (*after)->openDevice(cardfile).has_value());
        after = std::unexpected(std::make_error_code(std::errc::io_error));
        check("hold: that one ending gives the console back", wait_line("restore", 2, 2000));
    }

    // --- Liveness ---------------------------------------------------------------
    check("daemon still alive after all connections", ::kill(g_daemon, 0) == 0);

    // --- Stopping (service xsessiond stop) while a compositor owns the seat ---
    // The console is handed back and the daemon exits cleanly; the compositor
    // sees its connection close.
    {
        auto owner = XsessiondDeviceManager::create();
        const bool took = owner && (*owner)->takeSeat();
        check("stop: a compositor owns the seat", took);
        const int restores = count_line("restore");
        ::kill(g_daemon, SIGTERM);
        int status = -1;
        bool exited = false;
        for (int i = 0; i < 300 && !exited; ++i) {
            exited = ::waitpid(g_daemon, &status, WNOHANG) == g_daemon;
            if (!exited) { struct timespec ts{0, 10 * 1000 * 1000}; ::nanosleep(&ts, nullptr); }
        }
        if (exited) g_daemon = -1;
        check("stop: daemon exits cleanly on SIGTERM",
              exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        check("stop: console handed back first", count_line("restore") == restores + 1);
        check("stop: compositor sees the connection close",
              owner && wait_readable((*owner)->getFd(), 1000) && !(*owner)->dispatch().has_value());
        struct stat st{};
        check("stop: socket removed", ::stat(g_sock.c_str(), &st) != 0);
    }

    ::unlink(devfile.c_str());
    ::unlink(cardfile.c_str());
    ::unlink(eventfile.c_str());
    ::rmdir(g_devdir.c_str());
    std::printf("== %s ==\n", g_fails == 0 ? "SMOKE TEST PASSED" : "SMOKE TEST FAILED");
    return g_fails == 0 ? 0 : 1;
}
