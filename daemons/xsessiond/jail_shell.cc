// A shell in a jail: what jail_plan.h says, done. Runs in xsessiond, as root.
//
// Nothing here takes a path, a name or a command from whoever asked: the account is the
// uid of the desktop that asked, and everything else follows from the computer's own files.
// Whatever fails on the way, the jail is taken apart again and no shell is started: never
// one outside it instead.

#include "xserver/jail_shell.h"
#include "xserver/jail_plan.h"

#include <sys/param.h>   // (before jail.h, which needs its sizes)

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <jail.h>
#include <login_cap.h>
#include <map>
#include <pwd.h>
#include <signal.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/jail.h>
#include <sys/mount.h>
#include <sys/procctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::jailshell {
namespace {

void say(const char* what, const std::string& of, int error) {
    std::fprintf(stderr, "xsessiond: jailed shell: %s %s: %s\n", what, of.c_str(), error ? std::strerror(error) : "done");
}

// A small file of the computer's own, whole; "" if it isn't there or is too big.
std::string readAll(const std::string& path, size_t most = 4u << 20) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string out;
    char buf[65536];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0 && out.size() <= most) out.append(buf, static_cast<size_t>(n));
    ::close(fd);
    return n < 0 || out.size() > most ? std::string() : out;
}

// A new file in the jail's root, which nothing but this has written to yet.
bool writeNew(const std::string& path, const std::string& text, mode_t mode) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return false;
    size_t at = 0;
    while (at < text.size()) {
        const ssize_t n = ::write(fd, text.data() + at, text.size() - at);
        if (n <= 0) break;
        at += static_cast<size_t>(n);
    }
    const bool ok = at == text.size() && ::fchmod(fd, mode) == 0;
    ::close(fd);
    return ok;
}

// One of the computer's own programs, run with these words and nothing else (no shell);
// its exit status, or -1.
int run(const std::vector<std::string>& argv) {
    const pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> a;
        for (const auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        const int null = ::open("/dev/null", O_RDWR);
        if (null >= 0) { ::dup2(null, 0); ::dup2(null, 1); }
        ::closefrom(3);
        char* const env[] = {const_cast<char*>("PATH=/sbin:/bin:/usr/sbin:/usr/bin"), nullptr};
        ::execve(a[0], a.data(), env);
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// nmount(2): names and values, each ended by a NUL.
int mountWith(std::vector<std::pair<std::string, std::string>> options, int flags) {
    std::vector<struct iovec> iov;
    for (auto& [name, value] : options) {
        iov.push_back({const_cast<char*>(name.c_str()), name.size() + 1});
        iov.push_back({const_cast<char*>(value.c_str()), value.size() + 1});
    }
    return ::nmount(iov.data(), static_cast<u_int>(iov.size()), flags) == 0 ? 0 : errno;
}

int mountOne(const Mount& m) {
    // No setuid program has its rights in any of them.
    int flags = MNT_NOSUID;
    if (m.read_only) flags |= MNT_RDONLY;
    if (!m.runs) flags |= MNT_NOEXEC;
    switch (m.kind) {
    case Mount::Kind::Memory:
        return mountWith({{"fstype", "tmpfs"}, {"fspath", m.to}, {"size", std::to_string(m.bytes)},
                          {"mode", m.runs ? "755" : "1777"}}, flags);
    case Mount::Kind::Folder:
        return mountWith({{"fstype", "nullfs"}, {"fspath", m.to}, {"target", m.from}}, flags);
    case Mount::Kind::Devices: {
        // (Programs aren't run from it, but its devices are opened: not MNT_NODEV's business.)
        if (const int e = mountWith({{"fstype", "devfs"}, {"fspath", m.to}}, MNT_NOSUID | MNT_NOEXEC)) return e;
        // A ruleset of the plan's own: everything hidden, then its few shown. It is set on
        // the mount, so it holds for what comes later too (a disk put in stays hidden), and
        // applied to what is there now.
        const std::string set = std::to_string(kDevRuleset);
        (void)run({"/sbin/devfs", "rule", "-s", set, "delset"});   // (an older one of the same number)
        if (run({"/sbin/devfs", "rule", "-s", set, "add", "hide"}) != 0) return EIO;
        for (const auto& d : devices())
            if (run({"/sbin/devfs", "rule", "-s", set, "add", "path", d, "unhide"}) != 0) return EIO;
        if (run({"/sbin/devfs", "-m", m.to, "ruleset", set}) != 0) return EIO;
        if (run({"/sbin/devfs", "-m", m.to, "rule", "applyset"}) != 0) return EIO;
        return 0;
    }
    }
    return EINVAL;
}

// Everything mounted at `root` or under it, the deepest first, is taken away; then the
// folder itself. Whatever is there: it asks the kernel, not the plan.
void takeApart(const std::string& root) {
    for (int round = 0; round < 3; ++round) {
        int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
        std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 16);
        n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
        std::vector<std::string> ours;
        for (int i = 0; i < n; ++i) {
            const std::string at = all[static_cast<size_t>(i)].f_mntonname;
            if (at == root || at.starts_with(root + "/")) ours.push_back(at);
        }
        if (ours.empty()) break;
        std::sort(ours.begin(), ours.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        for (const auto& at : ours)
            if (::unmount(at.c_str(), MNT_FORCE) != 0) say("unmounting", at, errno);
    }
    if (::rmdir(root.c_str()) != 0 && errno != ENOENT) say("removing", root, errno);
}

bool inWheel(const struct passwd& pw) {
    gid_t groups[NGROUPS_MAX + 1];
    int n = static_cast<int>(std::size(groups));
    if (::getgrouplist(pw.pw_name, pw.pw_gid, groups, &n) < 0) return true;   // (can't be told: as if)
    for (int i = 0; i < n; ++i)
        if (groups[i] == 0) return true;
    return pw.pw_uid == 0 || pw.pw_gid == 0;
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < text.size()) {
        const size_t end = std::min(text.find('\n', at), text.size());
        if (end > at && text[at] != '#') out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// The slave end of a pseudo-terminal, and nothing else: not a file, a disk or a console.
bool isPty(int fd) {
    struct stat st{};
    char name[64] = {};
    return fd >= 0 && ::fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && ::isatty(fd) &&
           ::fdevname_r(fd, name, sizeof(name)) != nullptr && std::strncmp(name, "pts/", 4) == 0;
}

// The jail for `a`, made now: its id, or -errno with nothing of it left.
int make(const Account& a, bool network) {
    const std::string root = rootOf(a.uid);
    takeApart(root);                                             // (what an earlier one left)
    const std::string roots(kRoots);
    (void)::mkdir("/var/run/xsessiond", 0711);
    (void)::mkdir(roots.c_str(), 0711);
    struct stat st{};
    if (::lstat(roots.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022)) return -EPERM;
    if (::mkdir(root.c_str(), 0755) != 0) return -errno;

    const auto failed = [&](const char* what, const std::string& of, int error) {
        say(what, of, error);
        takeApart(root);
        return -(error ? error : EIO);
    };
    const auto all = mounts(a);
    if (const int e = mountOne(all.front())) return failed("mounting", all.front().to, e);
    for (const auto& f : folders(a))
        if (::mkdir((root + f).c_str(), 0755) != 0) return failed("making", root + f, errno);

    // Its /etc: the account and root, with no password of anybody's.
    const std::string etc = root + "/etc";
    if (!writeNew(etc + "/master.passwd", masterPasswd(a), 0600)) return failed("writing", etc + "/master.passwd", errno);
    if (run({"/usr/sbin/pwd_mkdb", "-p", "-d", etc, etc + "/master.passwd"}) != 0) return failed("making", etc + "/pwd.db", EIO);
    for (const char* secret : {"/master.passwd", "/spwd.db"})
        if (::unlink((etc + secret).c_str()) != 0 && errno != ENOENT) return failed("removing", etc + secret, errno);
    if (!writeNew(etc + "/group", group(a), 0644)) return failed("writing", etc + "/group", errno);
    for (const auto& f : copied(network))
        if (const std::string text = readAll(f); !text.empty() && !writeNew(root + f, text, 0644)) return failed("copying", f, errno);
    (void)::symlink("/usr/share/misc/termcap", (etc + "/termcap").c_str());

    for (size_t i = 1; i < all.size(); ++i)
        if (const int e = mountOne(all[i])) return failed("mounting", all[i].to, e);
    // The root itself is only read from here on.
    if (const int e = mountWith({{"fstype", "tmpfs"}, {"fspath", root}}, MNT_UPDATE | MNT_RDONLY | MNT_NOSUID))
        return failed("closing", root, e);

    char host[MAXHOSTNAMELEN] = "computer";
    (void)::gethostname(host, sizeof(host) - 1);
    const auto want = settings(a, network, host);
    std::vector<struct jailparam> params(want.size());
    size_t made = 0;
    bool ok = true;
    for (; ok && made < want.size(); ++made) {
        ok = ::jailparam_init(&params[made], want[made].name.c_str()) == 0;
        if (ok && ::jailparam_import(&params[made], want[made].value.c_str()) != 0) { ok = false; ++made; }
    }
    const int jid = ok ? ::jailparam_set(params.data(), static_cast<unsigned>(want.size()), JAIL_CREATE) : -1;
    const int error = errno;
    ::jailparam_free(params.data(), static_cast<unsigned>(made));
    if (jid < 0) {
        std::fprintf(stderr, "xsessiond: jailed shell: %s\n", jail_errmsg);
        return failed("making the jail", nameOf(a.uid), error);
    }
    return jid;
}

// In the child that becomes the shell. Never returns. `tell` is a pipe's end that closes by
// itself when the shell is run: a step that fails is written to it first, with why.
[[noreturn]] void become(const Account& a, const struct passwd& pw, int jid, int pty, int tell) {
    const auto failed = [tell](int step) {
        const int said[2] = {step, errno};
        (void)!::write(tell, said, sizeof(said));
        ::_exit(70);
    };
    if (::setsid() < 0) failed(2);
    if (::ioctl(pty, TIOCSCTTY, 0) != 0) failed(3);
    if (::dup2(pty, 0) < 0 || ::dup2(pty, 1) < 0 || ::dup2(pty, 2) < 0) failed(4);
    if (tell != 3) {
        if (::dup2(tell, 3) < 0) failed(4);
        tell = 3;
    }
    (void)::fcntl(3, F_SETFD, FD_CLOEXEC);
    ::closefrom(4);
    // It becomes the account out here, where root still has its rights: its own group and
    // no other (not the computer's list for it, which may have video or operator), its
    // limits, priority, umask and login class. Only the effective root stays, which going
    // into the jail needs; in there root has no rights, and putting it down takes none.
    const gid_t own = pw.pw_gid;
    if (::setlogin(pw.pw_name) != 0) failed(5);
    if (::setgroups(1, &own) != 0 || ::setresgid(own, own, own) != 0) failed(5);
    if (::setusercontext(nullptr, &pw, pw.pw_uid, LOGIN_SETRESOURCES | LOGIN_SETPRIORITY | LOGIN_SETUMASK | LOGIN_SETLOGINCLASS) != 0) failed(5);
    if (::setresuid(pw.pw_uid, 0, 0) != 0) failed(5);
    if (::jail_attach(jid) != 0) failed(1);
    if (::setresuid(pw.pw_uid, pw.pw_uid, pw.pw_uid) != 0) failed(6);
    gid_t groups[NGROUPS_MAX + 1];
    const int n = ::getgroups(static_cast<int>(std::size(groups)), groups);
    uid_t ru = 0, eu = 0, su = 0;
    gid_t rg = 0, eg = 0, sg = 0;
    const bool known = ::getresuid(&ru, &eu, &su) == 0 && ::getresgid(&rg, &eg, &sg) == 0;
    errno = EPERM;
    if (n < 0 || !known || !asItShouldBe(a, ru, eu, su, rg, eg, sg, {groups, groups + n})) failed(6);
    if (::setuid(0) == 0 || ::seteuid(0) == 0) failed(7);        // (root can't be had back)
    // Nor any right by a program run from here on.
    int on = PROC_NO_NEW_PRIVS_ENABLE;
    if (::procctl(P_PID, 0, PROC_NO_NEW_PRIVS_CTL, &on) != 0) failed(10);
    if (::chdir(a.home.c_str()) != 0) failed(8);
    for (const int sig : {SIGPIPE, SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGCHLD}) ::signal(sig, SIG_DFL);
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    const auto env = environment(a);
    std::vector<char*> e;
    for (const auto& s : env) e.push_back(const_cast<char*>(s.c_str()));
    e.push_back(nullptr);
    const std::string as = "-" + a.shell.substr(a.shell.rfind('/') + 1);   // a login shell: it reads the profile
    char* const argv[] = {const_cast<char*>(as.c_str()), nullptr};
    ::execve(a.shell.c_str(), argv, e.data());
    failed(9);
    ::_exit(70);
}

std::map<uid_t, std::vector<int64_t>> g_starts;

}  // namespace

int start(uid_t uid, int pty) noexcept try {
    if (!isPty(pty)) return ENOTTY;
    struct passwd pw{};
    struct passwd* found = nullptr;
    char buf[4096];
    if (::getpwuid_r(uid, &pw, buf, sizeof(buf), &found) != 0 || !found) return EPERM;
    struct group gr{};
    struct group* group_found = nullptr;
    char group_buf[4096];
    if (::getgrgid_r(pw.pw_gid, &gr, group_buf, sizeof(group_buf), &group_found) != 0 || !group_found) return EPERM;
    const Account a{pw.pw_name, pw.pw_uid, pw.pw_gid, gr.gr_name, pw.pw_gecos ? pw.pw_gecos : "", pw.pw_dir ? pw.pw_dir : "",
                    pw.pw_shell ? pw.pw_shell : ""};
    if (const Refusal r = mayHave(a, inWheel(pw), lines(readAll("/etc/shells"))); r != Refusal::None) {
        std::fprintf(stderr, "xsessiond: jailed shell: none for uid %u (reason %d)\n", static_cast<unsigned>(uid), static_cast<int>(r));
        return EPERM;
    }
    // Its home folder is a folder of its own, where the plan takes it to be.
    struct stat st{};
    char real[PATH_MAX];
    if (::lstat(a.home.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != uid || !::realpath(a.home.c_str(), real) || a.home != real)
        return EPERM;

    auto& starts = g_starts[uid];
    const int64_t now = ::time(nullptr);
    std::erase_if(starts, [now](int64_t t) { return now - t >= 10; });
    if (tooMany(starts, now)) return EAGAIN;
    starts.push_back(now);

    int jid = ::jail_getid(nameOf(uid).c_str());
    if (jid < 0) {
        jid = make(a, networkAllowed(readAll(std::string(kNetworkFile)), a.login));
        if (jid < 0) return -jid;
        std::fprintf(stderr, "xsessiond: jailed shell: a jail for %s\n", a.login.c_str());
    }
    // Forked twice, so that the shell is nobody's to wait for here. The pipe says whether it
    // came to run: closed with nothing in it, it did.
    int told[2];
    if (::pipe2(told, O_CLOEXEC) != 0) return errno;
    const pid_t pid = ::fork();
    if (pid < 0) { const int e = errno; ::close(told[0]); ::close(told[1]); return e; }
    if (pid == 0) {
        ::close(told[0]);
        const pid_t shell = ::fork();
        if (shell < 0) ::_exit(1);
        if (shell == 0) become(a, pw, jid, pty, told[1]);
        ::_exit(0);
    }
    ::close(told[1]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) break;
    int said[2] = {0, 0};
    ssize_t n = 0;
    while ((n = ::read(told[0], said, sizeof(said))) < 0 && errno == EINTR) {}
    ::close(told[0]);
    if (n == static_cast<ssize_t>(sizeof(said))) {
        std::fprintf(stderr, "xsessiond: jailed shell: step %d of starting it failed: %s\n", said[0], std::strerror(said[1]));
        return said[1] ? said[1] : EIO;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : EIO;
} catch (...) {
    return ENOMEM;
}

void end(uid_t uid) noexcept try {
    const int jid = ::jail_getid(nameOf(uid).c_str());
    if (jid >= 0 && ::jail_remove(jid) != 0) say("ending", nameOf(uid), errno);   // (everything in it ends with it)
    struct stat st{};
    if (const std::string root = rootOf(uid); ::lstat(root.c_str(), &st) == 0) takeApart(root);
    g_starts.erase(uid);
} catch (...) {
}

void cleanUp() noexcept try {
    DIR* d = ::opendir(std::string(kRoots).c_str());
    if (!d) return;
    std::vector<uid_t> left;
    while (const dirent* e = ::readdir(d))
        if (const int64_t uid = uidOfRoot(e->d_name); uid >= 0) left.push_back(static_cast<uid_t>(uid));
    ::closedir(d);
    for (const uid_t uid : left) end(uid);
} catch (...) {
}

}  // namespace fbx::xserver::jailshell
