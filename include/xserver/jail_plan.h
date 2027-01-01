#pragma once

// A shell in a jail, for an account that doesn't administer the computer: what xsessiond
// builds and starts when the desktop's Terminal asks. Pure: nothing is opened, mounted or
// started here, so all of it is unit-tested. (jail_shell.cc does as this says, as root.)
//
// The jail's root is a small memory file system of its own, one for each account, at
// rootOf(uid). On it:
//   /bin /sbin /lib /libexec /usr   the computer's, only to read; no setuid program works
//   /etc                            made here: the account itself and root, no passwords
//   /dev                            the few devices of devfs's ruleset for jails
//   /tmp                            memory, a limited amount, nothing runs from it
//   /home/<login>                   the account's home folder, as it is: the one place to change
// Nobody else's home is there, nor /var, /root, /boot or another drive. Nothing of the
// request decides any of it: the account is the one whose desktop asked.
//
// The jail lives as long as the account's desktop session: every tab's shell is in the one
// jail (they share /tmp, and see each other's programs, as on a computer of their own).

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::jailshell {

inline constexpr std::string_view kRoots      = "/var/run/xsessiond/jails";   // one folder per uid
inline constexpr std::string_view kNamePrefix = "fbx-shell-";                 // the jail's name, then the uid
inline constexpr uint64_t         kRootBytes  = 16u << 20;                    // /etc and the mount points
inline constexpr uint64_t         kTmpBytes   = 256u << 20;
inline constexpr int              kDevRuleset = 4200;                         // devfs's ruleset for it, made of devices()
inline constexpr uint32_t         kFirstPerson = 1000, kLastPerson = 65533;   // (login_people.h's)
inline constexpr int              kShellsMost = 16;                           // at once, in one jail

struct Account {
    std::string login;
    uint32_t    uid = 0, gid = 0;
    std::string group;       // the name of `gid`
    std::string full_name, home, shell;
};

// A path with nothing to resolve in it: absolute, no "//", "." or "..", no "/" at its end,
// and only what a login's folder has in its name.
[[nodiscard]] inline bool plainPath(std::string_view p) noexcept {
    if (p.size() < 2 || p.size() > 255 || p[0] != '/' || p.back() == '/') return false;
    size_t at = 1;
    while (at <= p.size()) {
        const size_t end = std::min(p.find('/', at), p.size());
        const std::string_view part = p.substr(at, end - at);
        if (part.empty() || part == "." || part == "..") return false;
        for (const char c : part) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if (!ok) return false;
        }
        at = end + 1;
    }
    return true;
}

// A name for passwd and group: what pw(8) takes, and nothing that ends a field or a line.
[[nodiscard]] inline bool plainName(std::string_view s) noexcept {
    if (s.empty() || s.size() > 32) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    }) && s[0] != '-';
}

// The full name goes into a file of fields and lines: nothing in it may end either.
[[nodiscard]] inline std::string plainFullName(std::string_view s) {
    std::string out;
    for (const char c : s.substr(0, 64))
        if (c != ':' && c != ',' && static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out.push_back(c);
    return out;
}

enum class Refusal { None, NotAPerson, Administrator, Group, Name, Home, Shell };

// May this account have a jailed shell? `administers`: it is in the group wheel (then it has
// a shell of its own, and needs none here). `shells`: the lines of /etc/shells.
[[nodiscard]] inline Refusal mayHave(const Account& a, bool administers, const std::vector<std::string>& shells) noexcept {
    if (a.uid < kFirstPerson || a.uid > kLastPerson) return Refusal::NotAPerson;
    if (administers) return Refusal::Administrator;
    // A group of the system's (wheel, operator, video…) as its own would come along.
    if (a.gid < kFirstPerson || a.gid > kLastPerson) return Refusal::Group;
    if (!plainName(a.login) || !plainName(a.group)) return Refusal::Name;
    // Its folder is put at /home/<something>, one folder deep: nothing of the system's is under it.
    const std::string_view home = a.home;
    if (!plainPath(home) || !home.starts_with("/home/") || home.find('/', 6) != std::string_view::npos) return Refusal::Home;
    if (!plainPath(a.shell) || std::find(shells.begin(), shells.end(), a.shell) == shells.end()) return Refusal::Shell;
    // (One of the computer's own programs: they are all that is there to run as a shell.)
    const std::string_view sh = a.shell;
    if (!sh.starts_with("/bin/") && !sh.starts_with("/usr/bin/") && !sh.starts_with("/usr/local/bin/")) return Refusal::Shell;
    return Refusal::None;
}

[[nodiscard]] inline std::string rootOf(uint32_t uid) { return std::string(kRoots) + "/" + std::to_string(uid); }
[[nodiscard]] inline std::string nameOf(uint32_t uid) { return std::string(kNamePrefix) + std::to_string(uid); }

// The uid of a folder's name in kRoots, or -1: what is cleaned up after a crash is only
// what this made.
[[nodiscard]] inline int64_t uidOfRoot(std::string_view name) noexcept {
    if (name.empty() || name.size() > 5 || name[0] == '0') return -1;
    int64_t n = 0;
    for (const char c : name) {
        if (c < '0' || c > '9') return -1;
        n = n * 10 + (c - '0');
    }
    return n >= kFirstPerson && n <= kLastPerson ? n : -1;
}

struct Mount {
    enum class Kind { Memory, Folder, Devices } kind = Kind::Folder;
    std::string from;             // of a Folder: the computer's own
    std::string to;               // in the jail's root (with it)
    bool        read_only = true;
    bool        runs = true;      // programs may be run from it (never a setuid one's rights)
    uint64_t    bytes = 0;        // of a Memory: at most
};

// What is mounted, in this order (and taken away in the other). Every one without setuid.
[[nodiscard]] inline std::vector<Mount> mounts(const Account& a) {
    const std::string root = rootOf(a.uid);
    std::vector<Mount> out;
    out.push_back({Mount::Kind::Memory, {}, root, false, true, kRootBytes});      // (made read-only once filled)
    for (const char* dir : {"/bin", "/sbin", "/lib", "/libexec", "/usr"})
        out.push_back({Mount::Kind::Folder, dir, root + dir, true, true, 0});
    out.push_back({Mount::Kind::Devices, {}, root + "/dev", false, false, 0});
    out.push_back({Mount::Kind::Memory, {}, root + "/tmp", false, false, kTmpBytes});
    out.push_back({Mount::Kind::Folder, a.home, root + a.home, false, true, 0});
    return out;
}

// What is left to be seen in its /dev, everything else hidden: no disk, no display, no
// keyboard or mouse, no sound, no memory of the kernel's. (devfs(8)'s path patterns.) They
// are the rules of a ruleset set on the mount, so a device that comes later (a stick put in)
// is hidden too, and a terminal that comes later is seen.
[[nodiscard]] inline std::vector<std::string> devices() {
    return {"null", "zero", "random", "urandom", "fd", "fd/*", "stdin", "stdout", "stderr", "ptmx", "pts", "pts/*"};
}

// Whom an administrator has allowed the network in their shell: one login on a line of
// kNetworkFile (which only root writes). Nobody, unless it says so.
inline constexpr std::string_view kNetworkFile = "/var/db/freebsd-x/shell-network";
[[nodiscard]] inline bool networkAllowed(std::string_view text, std::string_view login) noexcept {
    if (login.empty()) return false;
    size_t at = 0;
    while (at < text.size()) {
        const size_t end = std::min(text.find('\n', at), text.size());
        if (text.substr(at, end - at) == login) return true;
        at = end + 1;
    }
    return false;
}

// No more shells are started for one account than this many in ten seconds: `starts` are
// the times of those before, in seconds.
[[nodiscard]] inline bool tooMany(const std::vector<int64_t>& starts, int64_t now) noexcept {
    return std::count_if(starts.begin(), starts.end(), [now](int64_t t) { return now - t < 10; }) >= 8;
}

// The folders made in the root before anything is mounted on them (and /etc, /var/run).
[[nodiscard]] inline std::vector<std::string> folders(const Account& a) {
    return {"/bin", "/sbin", "/lib", "/libexec", "/usr", "/dev", "/tmp", "/etc", "/var", "/var/run", "/home", a.home};
}

// /etc/master.passwd's text, for pwd_mkdb to make passwd and pwd.db of (the two files with
// passwords in them, master.passwd and spwd.db, are then taken away: nobody signs in there).
[[nodiscard]] inline std::string masterPasswd(const Account& a) {
    return "root:*:0:0::0:0:Charlie &:/root:/usr/sbin/nologin\n" +
           a.login + ":*:" + std::to_string(a.uid) + ":" + std::to_string(a.gid) + "::0:0:" + plainFullName(a.full_name) + ":" + a.home + ":" + a.shell + "\n";
}

// /etc/group: its own group, and wheel with nobody but root in it. None of the groups that
// open a device or the consoles (operator, video, dialer…) exists there.
[[nodiscard]] inline std::string group(const Account& a) {
    return "wheel:*:0:root\n" + a.group + ":*:" + std::to_string(a.gid) + ":\n";
}

// The computer's own files of /etc that are copied in as they are, where they exist: none
// holds a secret. (Not rc.conf, wpa_supplicant.conf, ssh keys, master.passwd or spwd.db.)
[[nodiscard]] inline std::vector<std::string> copied(bool network) {
    std::vector<std::string> out{"/etc/shells", "/etc/profile", "/etc/csh.cshrc", "/etc/csh.login", "/etc/login.conf", "/etc/login.conf.db",
                                 "/etc/localtime", "/etc/termcap.small", "/etc/nsswitch.conf", "/etc/services", "/etc/protocols",
                                 "/var/run/ld-elf.so.hints", "/var/run/ld-elf32.so.hints"};
    if (network)
        for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/netconfig"}) out.emplace_back(f);
    return out;
}

// The jail's settings. Nothing is allowed in it that a jail can be refused; with no network
// it has no address of either kind (not even its own loopback).
struct Setting { std::string name, value; };
[[nodiscard]] inline std::vector<Setting> settings(const Account& a, bool network, std::string_view host) {
    const std::string net = network ? "inherit" : "disable";
    return {
        {"name", nameOf(a.uid)},
        {"path", rootOf(a.uid)},
        {"host.hostname", std::string(host)},
        {"persist", "true"},                 // (until its desktop session ends: xsessiond removes it)
        {"securelevel", "3"},
        {"children.max", "0"},
        {"enforce_statfs", "2"},
        {"devfs_ruleset", std::to_string(kDevRuleset)},
        {"ip4", net},
        {"ip6", net},
        {"allow.set_hostname", "false"},
        {"allow.sysvipc", "false"},
        {"allow.raw_sockets", "false"},
        {"allow.chflags", "false"},
        {"allow.mount", "false"},
        {"allow.quotas", "false"},
        {"allow.socket_af", "false"},
        {"allow.mlock", "false"},
        {"allow.reserved_ports", "false"},
        {"allow.read_msgbuf", "false"},
        {"allow.unprivileged_proc_debug", "false"},
        // Root has no rights in there. (The shell becomes the account before it goes in,
        // keeping only the effective root that going in needs, and puts that down inside:
        // which takes no right.)
        {"allow.suser", "false"},
    };
}

// The shell's environment: the account's own, and none of the desktop's (no way to its
// services goes in: their sockets aren't in the jail either).
[[nodiscard]] inline std::vector<std::string> environment(const Account& a) {
    return {"HOME=" + a.home, "USER=" + a.login, "LOGNAME=" + a.login, "SHELL=" + a.shell,
            "PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin:" + a.home + "/bin",
            "TERM=xterm-256color", "COLORTERM=truecolor", "LANG=C.UTF-8", "PWD=" + a.home};
}

// Checked in the jail, as the account, just before the shell is run: it is who it should
// be (the saved ids too: root can't be had back), and in no group but its own.
[[nodiscard]] inline bool asItShouldBe(const Account& a, uint32_t uid, uint32_t euid, uint32_t suid, uint32_t gid, uint32_t egid, uint32_t sgid,
                                       const std::vector<uint32_t>& groups) noexcept {
    if (uid != a.uid || euid != a.uid || suid != a.uid || gid != a.gid || egid != a.gid || sgid != a.gid) return false;
    return std::all_of(groups.begin(), groups.end(), [&](uint32_t g) { return g == a.gid; });
}

}  // namespace fbx::xserver::jailshell
