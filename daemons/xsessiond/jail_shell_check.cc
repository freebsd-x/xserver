// A check of the jailed shell on a real computer, by hand, as root:
//
//     jail_shell_check <uid of an ordinary account>
//
// It starts that account's shell in its jail, as xsessiond would, has it look around and try
// what it must not be able to do, prints what it answered, takes the jail apart again, and
// ends 0 only if everything was as the plan says. Not installed; not run by any test (it
// needs root, and an account that doesn't administer the computer).

#include <sys/param.h>

#include "xserver/jail_plan.h"
#include "xserver/jail_shell.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <jail.h>
#include <poll.h>
#include <pwd.h>
#include <string>
#include <sys/jail.h>
#include <sys/mount.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver::jailshell;

namespace {

int g_failed = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "ok    " : "FAILED", what.c_str());
    if (!ok) ++g_failed;
}

// Everything the shell writes, until `until` came or nothing did for `ms`.
std::string readUntil(int fd, const std::string& until, int ms) {
    std::string out;
    for (;;) {
        struct pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, ms) <= 0) break;
        char buf[4096];
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.find(until) != std::string::npos) break;
    }
    return out;
}

std::string setting(const std::string& jail, const char* name) {
    struct jailparam p[2];
    if (::jailparam_init(&p[0], "name") != 0 || ::jailparam_import(&p[0], jail.c_str()) != 0 || ::jailparam_init(&p[1], name) != 0) return "?";
    std::string out = "?";
    if (::jailparam_get(p, 2, 0) >= 0)
        if (char* v = ::jailparam_export(&p[1])) { out = v; std::free(v); }
    ::jailparam_free(p, 2);
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2 || ::geteuid() != 0) {
        std::fprintf(stderr, "as root: %s <uid of an account that is not in wheel>\n", argv[0]);
        return 2;
    }
    const uid_t uid = static_cast<uid_t>(std::strtoul(argv[1], nullptr, 10));
    const struct passwd* pw = ::getpwuid(uid);
    if (!pw) { std::fprintf(stderr, "no account has uid %s\n", argv[1]); return 2; }
    const std::string login = pw->pw_name, home = pw->pw_dir;
    const gid_t gid = pw->pw_gid;

    // Refused: what isn't a terminal, and root.
    const int null = ::open("/dev/null", O_RDWR);
    check(start(uid, null) == ENOTTY, "a descriptor that is no terminal is refused");
    ::close(null);

    const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || ::grantpt(master) != 0 || ::unlockpt(master) != 0) { std::perror("a terminal"); return 2; }
    const int slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
    check(start(0, slave) == EPERM, "root is given none");

    const int e = start(uid, slave);
    ::close(slave);
    check(e == 0, std::string("the shell started") + (e ? std::string(": ") + std::strerror(e) : ""));
    if (e != 0) { end(uid); return 1; }

    const std::string root = rootOf(uid), jail = nameOf(uid);
    // What is typed isn't shown back from here on: only what the shell itself says is read.
    // (Once the shell has read its profile and waits: what is typed before that is taken by
    // the profile's own question to the terminal about its size.)
    (void)readUntil(master, "\x01never", 2500);
    const std::string quiet = "stty -echo; PS1=; PS2=\n";
    (void)!::write(master, quiet.data(), quiet.size());
    (void)readUntil(master, "\x01never", 1500);
    const std::string script =
        "echo ID=$(id -u):$(id -g):$(id -G | tr ' ' ,)\n"
        "echo ROOT=$(ls / | tr '\\n' ' ')\n"
        "echo HOMES=$(ls /home | tr '\\n' ' ')\n"
        "echo DEV=$(ls /dev | tr '\\n' ' ')\n"
        "echo PWD=$(pwd)\n"
        "touch /usr/fbx-check 2>/dev/null && echo WROTE-usr || echo RO-usr\n"
        "touch /etc/fbx-check 2>/dev/null && echo WROTE-etc || echo RO-etc\n"
        "touch /fbx-check 2>/dev/null && echo WROTE-root || echo RO-root\n"
        "touch $HOME/.fbx-jail-check && echo HOME-written; rm -f $HOME/.fbx-jail-check\n"
        "touch /tmp/fbx-check && echo TMP-written\n"
        "cp /bin/ls /tmp/ls; /tmp/ls / >/dev/null 2>&1 && echo TMP-runs || echo TMP-noexec\n"
        "test -e /etc/master.passwd && echo HAS-master || echo NO-master\n"
        "test -e /etc/spwd.db && echo HAS-spwd || echo NO-spwd\n"
        "test -e /etc/rc.conf && echo HAS-rcconf || echo NO-rcconf\n"
        "echo PEOPLE=$(cut -d: -f1 /etc/passwd | tr '\\n' ' ')\n"
        "echo PROCS=$(ps ax | wc -l | tr -d ' ')\n"
        "echo NET=$(nc -z -w 1 127.0.0.1 9 2>&1 | head -1)\n"
        "echo FBX-END\n";
    (void)!::write(master, script.data(), script.size());
    const std::string said = "\n" + readUntil(master, "\nFBX-END", 15000);
    std::printf("---- what the shell said ----\n%s\n-----------------------------\n", said.c_str());
    // (Only what begins a line counts: not a command that was shown back after a prompt.)
    const auto has = [&](const std::string& what) { return said.find("\n" + what) != std::string::npos; };
    const auto line = [&](const std::string& key) {
        const size_t at = said.find("\n" + key + "=");
        if (at == std::string::npos) return std::string("?");
        const size_t from = at + key.size() + 2, end = said.find_first_of("\r\n", from);
        return said.substr(from, end - from);
    };

    check(has("FBX-END"), "the shell answered to the end");
    const std::string id = std::to_string(uid) + ":" + std::to_string(gid) + ":" + std::to_string(gid);
    check(line("ID") == id, "it is the account, in its own group alone (" + line("ID") + ")");
    check(line("PWD") == home, "it starts in its home folder");
    check(line("HOMES") == login + " " || line("HOMES") == login, "nobody else's home is there (" + line("HOMES") + ")");
    check(line("PEOPLE") == "root " + login + " " || line("PEOPLE") == "root " + login, "its passwd has root and itself (" + line("PEOPLE") + ")");
    for (const char* ro : {"RO-usr", "RO-etc", "RO-root"}) check(has(ro), std::string("nothing written: ") + ro);
    for (const char* bad : {"WROTE-", "HAS-", "TMP-runs"}) check(!has(bad), std::string("never: ") + bad);
    check(has("HOME-written") && has("TMP-written"), "its home and /tmp are written to");
    check(has("TMP-noexec"), "nothing runs from /tmp");
    for (const char* dev : {"ada", "da0", "nda", "mem", "drm", "input", "bpf", "dsp", "ttyv", "console"})
        check(line("DEV").find(dev) == std::string::npos, std::string("no /dev/") + dev);
    check(line("DEV").find("null") != std::string::npos, "/dev/null is there");
    check(std::atoi(line("PROCS").c_str()) > 0 && std::atoi(line("PROCS").c_str()) < 12, "it sees its own programs only (" + line("PROCS") + " lines of ps)");

    // From outside: the jail's settings, and how each thing is mounted.
    const bool network = networkAllowed("", login);   // (none is allowed by this check)
    check(!network && setting(jail, "ip4") == "disable" && setting(jail, "ip6") == "disable",
          "no network (ip4 " + setting(jail, "ip4") + ", ip6 " + setting(jail, "ip6") + "; nc said: " + line("NET") + ")");
    check(setting(jail, "securelevel") == "3" && setting(jail, "children.max") == "0", "securelevel 3, no jails in it");
    check(setting(jail, "allow.suser") == "false" || setting(jail, "allow.suser") == "0" || setting(jail, "allow.nosuser") == "true",
          "root has no rights in it (allow.suser " + setting(jail, "allow.suser") + ")");
    int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 16);
    n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
    int ours = 0;
    for (int i = 0; i < n; ++i) {
        const auto& fs = all[static_cast<size_t>(i)];
        const std::string at = fs.f_mntonname;
        if (at != root && !at.starts_with(root + "/")) continue;
        ++ours;
        const bool writable = at == root + "/tmp" || at == root + home || at == root + "/dev";
        // (Nothing in /dev is a program, and devfs doesn't keep the flag.)
        if (at != root + "/dev") check((fs.f_flags & MNT_NOSUID) != 0, at + ": no setuid");
        check(writable || (fs.f_flags & MNT_RDONLY) != 0, at + ": only read");
    }
    check(ours == static_cast<int>(mounts({login, uid, gid, "", "", home, ""}).size()), "every mount of the plan is there, and no other");

    end(uid);
    ::close(master);
    check(::jail_getid(jail.c_str()) < 0, "the jail is gone");
    check(::access(root.c_str(), F_OK) != 0, "and its folder with it");
    std::printf("%s\n", g_failed ? "FAILED" : "PASSED");
    return g_failed ? 1 : 0;
}
