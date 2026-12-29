#pragma once

// What Recovery does to the installed system, as the installer's plan does (install_plan.h):
// each action checked and turned into a fixed list of commands, every one an argv. Pure
// logic; the root helper runs them, from the recovery partition only.
//
// The system's pool is brought in at kSystem and never as this system's own; Recovery itself
// runs from another partition, so nothing here is in use. Going back and reinstalling leave
// /home alone (a file system of its own) and keep the system that was there, to go back to.

#include "xserver/disk_ops.h"
#include "xserver/install_plan.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::recovery {

using install::Step;
inline constexpr std::string_view kSystem = "/tmp/fbx-system";
inline constexpr std::string_view kNew = "/tmp/fbx-new";
inline const std::string kEnvs = std::string(install::kPool) + "/ROOT";

// A boot environment's name: bectl's own ("default", "freebsdx-1.0.0.202612251106").
inline bool goodEnv(std::string_view s) {
    return !s.empty() && s.size() <= 128 && install::plainWord(s, "_-.:") && s.front() != '-' && s.front() != '.';
}

namespace detail {
inline Step run(std::string say, std::vector<std::string> argv, bool may_fail = false, std::string input = {}) {
    Step s;
    s.say = std::move(say); s.argv = std::move(argv); s.may_fail = may_fail; s.input = std::move(input);
    return s;
}
}  // namespace detail

// The system's partition, by the name the installer gave it. Encrypted, it has GELI's mark (`geli
// dump` knows it) and no pool that can be seen, until it's attached with its password. While it's
// open, that name is gone and the pool is there: neither is asked about twice.
inline const std::string kSystemPart = "/dev/gpt/fbx-system";
inline std::vector<std::string> isEncrypted() { return {"/sbin/geli", "dump", kSystemPart}; }
inline Step openDisk(const std::string& password) {
    return detail::run("Opening the disk", {"/sbin/geli", "attach", "-j", "-", kSystemPart}, false, password + "\n");
}

// The pool, with nothing of it mounted; then `env` (the system that starts), to be read or changed.
inline std::vector<Step> open(const std::string& env, bool to_write) {
    using detail::run;
    if (!goodEnv(env)) return {};
    const std::string say = "Looking at the system", at(kSystem);
    std::vector<Step> out{run(say, {"/bin/mkdir", "-p", at}),
                          // (-f: a system that crashed never let go of it)
                          run(say, {"/sbin/zpool", "import", "-f", "-N", "-R", at, std::string(install::kPool)})};
    std::vector<std::string> mount{"/sbin/mount", "-t", "zfs"};
    if (!to_write) { mount.emplace_back("-o"); mount.emplace_back("ro"); }
    mount.push_back(kEnvs + "/" + env);
    mount.push_back(at);
    out.push_back(run(say, std::move(mount)));
    return out;
}

// Always last, also after something failed.
inline std::vector<Step> close() {
    using detail::run;
    const std::string say = "Finishing";
    return {run(say, {"/sbin/umount", "-f", std::string(kSystem) + "/home"}, true),
            run(say, {"/sbin/umount", "-f", std::string(kNew) + "/dev"}, true), run(say, {"/sbin/umount", "-f", std::string(kNew)}, true),
            run(say, {"/sbin/umount", "-f", std::string(kSystem)}, true),
            run(say, {"/sbin/zpool", "export", std::string(install::kPool)}, true)};
}

// The system as it was in `env`, from the next start on. The one now stays, to go forward again.
inline std::vector<Step> goBack(const std::string& env) {
    if (!goodEnv(env)) return {};
    return {detail::run("Going back", {"/sbin/bectl", "-r", kEnvs, "activate", env})};
}

// Every block read and, where there's a copy, mended. It goes on by itself, in the pool:
// `zpool status` says how far it is (scrubbed()).
inline std::vector<Step> check() {
    return {detail::run("Checking the disk", {"/sbin/zpool", "scrub", std::string(install::kPool)})};
}
struct Scrub { bool over = false; int percent = 0; bool damage = false; };
inline Scrub scrubbed(std::string_view status) {
    Scrub s;
    s.damage = status.find("errors: No known data errors") == std::string_view::npos;
    if (status.find("scrub in progress") == std::string_view::npos) { s.over = true; s.percent = 100; return s; }
    const size_t end = status.find("% done");
    size_t from = end;
    while (from != std::string_view::npos && from > 0 && (std::isdigit(static_cast<unsigned char>(status[from - 1])) || status[from - 1] == '.')) --from;
    if (end != std::string_view::npos) (void)std::from_chars(status.data() + from, status.data() + end, s.percent);
    s.percent = std::clamp(s.percent, 0, 99);
    return s;
}

inline bool goodLogin(std::string_view s) { return !s.empty() && s.size() <= 32 && s.front() != '-' && install::plainWord(s, "_-."); }
inline std::vector<Step> setPassword(const std::string& login, const std::string& hash) {
    if (!goodLogin(login) || !install::goodHash(hash)) return {};
    return {detail::run("Setting the password", {"/usr/sbin/pw", "-R", std::string(kSystem), "usermod", "-n", login, "-H", "0"}, false, hash + "\n")};
}

// Everyone's files, to be copied to a stick (home_copy.h): only read. (/home is a file system of
// its own as the installer makes it; where it isn't, it's there with the system.)
inline std::vector<Step> openHomes() {
    return {detail::run("Looking at the files", {"/sbin/mount", "-t", "zfs", "-o", "ro", std::string(install::kPool) + "/home", std::string(kSystem) + "/home"}, true)};
}
// The folder in /home that's somebody's, by their account: "sam"; "" when it's anywhere else.
inline std::string homeFolder(std::string_view home) {
    constexpr std::string_view kHome = "/home/";
    if (!home.starts_with(kHome)) return {};
    home.remove_prefix(kHome.size());
    while (home.ends_with('/')) home.remove_suffix(1);
    return !home.empty() && home.size() <= 64 && home.front() != '.' && home.front() != '-' && install::plainWord(home, "_-.") ? std::string(home) : std::string{};
}

// The file systems that are somebody's (adduser gives each person one): "sam", "sam/photos", the
// outer ones first, from what `zfs list -H -r -o name zroot/home` says. Not opened, each would be
// an empty folder.
inline std::vector<std::string> homeSystems(std::string_view listed, const std::string& folder) {
    std::vector<std::string> out;
    const std::string homes = std::string(install::kPool) + "/home/";
    while (!folder.empty() && !listed.empty()) {
        const size_t end = std::min(listed.find('\n'), listed.size());
        std::string_view n = listed.substr(0, end);
        listed.remove_prefix(std::min(end + 1, listed.size()));
        if (!n.starts_with(homes)) continue;
        n.remove_prefix(homes.size());
        if (n != folder && !n.starts_with(folder + "/")) continue;
        if (install::plainWord(n, "_-./") && n.find("..") == std::string_view::npos && n.find("//") == std::string_view::npos && !n.ends_with('/')) out.emplace_back(n);
    }
    std::ranges::sort(out);
    return out;
}

// ── Who may ──

struct Person { std::string login, full_name, hash; bool admin = false; std::string home = {}; };

// The people of the installed system, from its own master.passwd and group: those who sign in,
// and of them the administrators (in wheel), who alone may use Recovery.
inline std::vector<Person> people(std::string_view passwd, std::string_view group) {
    const auto split = [](std::string_view s, char by) {
        std::vector<std::string_view> v;
        for (size_t at = 0;;) {
            const size_t end = s.find(by, at);
            v.push_back(s.substr(at, end == std::string_view::npos ? end : end - at));
            if (end == std::string_view::npos) return v;
            at = end + 1;
        }
    };
    std::vector<std::string_view> wheel;
    for (const auto l : split(group, '\n'))
        if (const auto f = split(l, ':'); f.size() == 4 && f[0] == "wheel") wheel = split(f[3], ',');
    std::vector<Person> out;
    for (const auto l : split(passwd, '\n')) {
        const auto f = split(l, ':');               // name:hash:uid:gid:class:change:expire:gecos:home:shell
        if (f.size() != 10 || f[0].empty() || f[0].front() == '#') continue;
        uint32_t uid = 0;
        const auto r = std::from_chars(f[2].data(), f[2].data() + f[2].size(), uid);
        if (r.ec != std::errc{} || r.ptr != f[2].data() + f[2].size() || uid < 1000 || uid >= 65533) continue;
        if (f[9].ends_with("/nologin") || f[9].ends_with("/false")) continue;
        out.push_back({std::string(f[0]), std::string(split(f[7], ',')[0]), std::string(f[1]), std::ranges::find(wheel, f[0]) != wheel.end(), std::string(f[8])});
    }
    return out;
}

// Only a person with a password that can be right: a locked account's ("*LOCKED*$6$…") can't.
inline const Person* administrator(const std::vector<Person>& all, std::string_view login) {
    const auto p = std::ranges::find(all, login, &Person::login);
    return p != all.end() && p->admin && install::goodHash(p->hash) ? &*p : nullptr;
}

// "login\npassword": whose, and the password as typed.
struct Key { std::string_view login, password; };
inline std::optional<Key> readKey(std::string_view text) {
    const size_t nl = text.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;
    const Key k{text.substr(0, nl), text.substr(nl + 1)};
    if (k.login.empty() || k.login.size() > 32 || !install::plainWord(k.login, "_-.") || k.login.front() == '-') return std::nullopt;
    if (k.password.empty() || k.password.size() > 255 || k.password.find_first_of(std::string_view("\n\0", 2)) != std::string_view::npos) return std::nullopt;
    return k;
}

// What the helper found, a line each: "admin|person\tlogin\tfull name", "now|env\tname",
// "fresh\tas-installed" when it can be reset; or "locked\tdisk" alone.
struct Row { std::string kind, name, full_name; };
inline std::vector<Row> readRows(std::string_view text) {
    std::vector<Row> out;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view l = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        const size_t a = l.find('\t');
        if (a == std::string_view::npos) continue;
        const size_t b = l.find('\t', a + 1);
        Row r{std::string(l.substr(0, a)), std::string(l.substr(a + 1, b == std::string_view::npos ? b : b - a - 1)),
              b == std::string_view::npos ? std::string{} : std::string(l.substr(b + 1))};
        if ((r.kind == "admin" || r.kind == "person" || r.kind == "now" || r.kind == "env" || r.kind == "locked" || r.kind == "fresh") && !r.name.empty()) out.push_back(std::move(r));
    }
    return out;
}

// ── What was asked ──

struct Ask {
    enum class What : uint8_t { GoBack, Reinstall, Check, Password, Copy, Reset, Erase };
    What what = What::Check;
    std::string env, login, hash;
    std::string to = {};               // Copy: the stick's partition, "da0s1", open in /media
    bool quick = false;                // Erase: what was erased isn't written over
};

// "what=…", "env=…", "login=…", "password_hash=…", "to=…", one a line; nothing if any of it is odd.
inline std::optional<Ask> readAsk(std::string_view text) {
    Ask a;
    bool said = false;
    std::vector<std::string_view> seen;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view l = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (l.empty()) continue;
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos) return std::nullopt;
        const auto name = l.substr(0, eq), v = l.substr(eq + 1);
        if (std::ranges::find(seen, name) != seen.end()) return std::nullopt;
        seen.push_back(name);
        if (name == "what") {
            said = true;
            if (v == "goback") a.what = Ask::What::GoBack;
            else if (v == "reinstall") a.what = Ask::What::Reinstall;
            else if (v == "check") a.what = Ask::What::Check;
            else if (v == "password") a.what = Ask::What::Password;
            else if (v == "copy") a.what = Ask::What::Copy;
            else if (v == "reset") a.what = Ask::What::Reset;
            else if (v == "erase") a.what = Ask::What::Erase;
            else return std::nullopt;
        } else if (name == "env") a.env = v;
        else if (name == "login") a.login = v;
        else if (name == "password_hash") a.hash = v;
        else if (name == "to") a.to = v;
        else if (name == "quick" && v == "1") a.quick = true;
        else return std::nullopt;
    }
    if (!said || (a.quick && a.what != Ask::What::Erase)) return std::nullopt;
    if (a.what == Ask::What::GoBack ? !goodEnv(a.env) : !a.env.empty()) return std::nullopt;
    if (a.what == Ask::What::Copy)
        return a.hash.empty() && goodLogin(a.login) && diskops::deviceName(a.to) ? std::optional(a) : std::nullopt;
    if (!a.to.empty()) return std::nullopt;
    if (a.what == Ask::What::Password ? setPassword(a.login, a.hash).empty() : !a.login.empty() || !a.hash.empty()) return std::nullopt;
    return a;
}

// What a reinstalled or reset system keeps of the old one besides /home: who may sign in, what this
// computer is called, its networks and its disk's layout. {file, it must be there, only a
// reinstalled one does}: those a reset leaves as they were installed, which is right for this
// computer's disk and display. A line in one of them may be what the reset is for.
struct Keep { std::string_view path; bool must; bool settings = false; };
inline constexpr std::array<Keep, 15> kKeep{{{"/etc/master.passwd", true}, {"/etc/group", true}, {"/etc/fstab", true, true}, {"/etc/rc.conf", true, true},
    {"/boot/loader.conf", true, true}, {"/etc/hostid", false}, {"/etc/localtime", false}, {"/etc/wall_cmos_clock", false}, {"/var/db/zoneinfo", false}, {"/etc/wpa_supplicant.conf", false},
    {"/etc/resolv.conf", false}, {"/etc/sysctl.conf", false, true}, {"/boot/lua/local.lua", false}, {"/usr/local/etc/freebsdx", false}, {"/etc/ssh", false}}};
// Where a reset puts the old ones, to look something up in.
inline constexpr std::string_view kBeforeReset = "/var/backups/before-reset";

// Of an rc.conf, what a reset carries over: the computer's name and its networks, as sysrc(8)
// takes them. Line by line, so whatever else is wrong in the file stays behind; and only plain
// values, as the file is a script.
inline std::vector<std::string> nameAndNetworks(std::string_view rc) {
    const auto ours = [](std::string_view n) {
        for (const std::string_view whole : {"hostname", "defaultrouter", "ipv6_defaultrouter", "cloned_interfaces", "background_dhclient", "static_routes"})
            if (n == whole) return true;
        for (const std::string_view start : {"ifconfig_", "wlans_", "create_args_", "route_"})
            if (n.size() > start.size() && n.starts_with(start)) return true;
        return false;
    };
    std::vector<std::string> out;
    while (!rc.empty()) {
        const size_t nl = rc.find('\n');
        std::string_view l = rc.substr(0, nl);
        rc = nl == std::string_view::npos ? std::string_view{} : rc.substr(nl + 1);
        while (!l.empty() && (l.front() == ' ' || l.front() == '\t')) l.remove_prefix(1);
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos || eq > 64 || !ours(l.substr(0, eq)) || !install::plainWord(l.substr(0, eq), "_")) continue;
        const std::string_view name = l.substr(0, eq);
        std::string_view v = l.substr(eq + 1), rest;
        if (!v.empty() && (v.front() == '"' || v.front() == '\'')) {
            const size_t end = v.find(v.front(), 1);
            if (end == std::string_view::npos) continue;
            rest = v.substr(end + 1);
            v = v.substr(1, end - 1);
        } else {
            const size_t end = std::min(v.find_first_of(" \t\r#"), v.size());
            rest = v.substr(end);
            v = v.substr(0, end);
        }
        const size_t more = rest.find_first_not_of(" \t\r");
        if (more != std::string_view::npos && rest[more] != '#') continue;     // (something else on the line)
        if (v.size() > 512 || !std::ranges::all_of(v, [](unsigned char c) {
                return std::isalnum(c) || std::string_view(" _-.:/,+%=@").find(static_cast<char>(c)) != std::string_view::npos; })) continue;
        const std::string start = std::string(name) + "=";
        std::erase_if(out, [&](const std::string& o) { return o.starts_with(start); });   // (the last one counts)
        out.push_back(start + std::string(v));
    }
    return out;
}

namespace detail {
// kKeep, from the system at kSystem to the one at kNew.
inline void keep(std::vector<Step>& out, const std::string& say, bool settings) {
    const std::string old(kSystem), at(kNew);
    for (const auto& k : kKeep) {
        if (k.settings && !settings) continue;
        const std::string p(k.path);
        out.push_back(run(say, {"/bin/cp", "-Rpf", old + p, at + p.substr(0, p.rfind('/') + 1)}, !k.must));
    }
    out.push_back(run(say, {"/usr/sbin/pwd_mkdb", "-p", "-d", at + "/etc", at + "/etc/master.passwd"}));
}
}  // namespace detail

// The snapshot of the system as it was put in, that the installer makes: "zroot/ROOT/default@as-installed",
// or in the environment it has moved to; from `zfs list -H -t snapshot -o name -r zroot/ROOT`. "": none.
inline std::string asInstalled(std::string_view list) {
    const std::string end = "@" + std::string(install::kAsInstalled);
    while (!list.empty()) {
        const size_t nl = list.find('\n');
        const std::string_view l = list.substr(0, nl);
        list = nl == std::string_view::npos ? std::string_view{} : list.substr(nl + 1);
        if (l.starts_with(kEnvs + "/") && l.ends_with(end) &&
            goodEnv(l.substr(kEnvs.size() + 1, l.size() - kEnvs.size() - 1 - end.size()))) return std::string(l);
    }
    return {};
}

// The system as it was put in, beside the one there is now, with that one's accounts, name and
// networks: a copy of the snapshot, which takes no time and no room. What was added since isn't
// in it, nor what was changed in the system's files. `rc`: the old one's rc.conf.
inline std::vector<Step> reset(const std::string& env, const std::string& snapshot, std::string_view rc = {}) {
    using detail::run;
    if (!goodEnv(env) || snapshot.empty() || asInstalled(snapshot) != snapshot) return {};
    const std::string at(kNew), set = kEnvs + "/" + env;
    std::string say = "Preparing";
    std::vector<Step> out{run(say, {"/bin/mkdir", "-p", at}),
                          run(say, {"/sbin/zfs", "clone", "-o", "mountpoint=/", "-o", "canmount=noauto", snapshot, set}),
                          run(say, {"/sbin/mount", "-t", "zfs", set, at})};
    say = "Keeping accounts and networks";
    detail::keep(out, say, false);
    // (By the file, not with -R: that runs in the new system, which has no /dev here.)
    for (auto& line : nameAndNetworks(rc)) out.push_back(run(say, {"/usr/sbin/sysrc", "-f", at + "/etc/rc.conf", std::move(line)}));
    const std::string old(kSystem), before = at + std::string(kBeforeReset);
    out.push_back(run(say, {"/bin/mkdir", "-p", "-m", "0700", before}, true));
    for (const char* p : {"/etc/rc.conf", "/etc/rc.conf.local", "/etc/rc.conf.d", "/etc/fstab", "/etc/sysctl.conf", "/boot/loader.conf", "/boot/loader.conf.local"})
        out.push_back(run(say, {"/bin/cp", "-Rpf", old + p, before + "/"}, true));
    out.push_back(run("Making it start", {"/sbin/bectl", "-r", kEnvs, "activate", env}));
    return out;
}

// The updater's log says when updates were last looked for (once a day). It's in a file system of
// its own, which a new system finds as it was: without it, the desktop looks soon after signing in.
inline std::vector<Step> lookAgain() {
    using detail::run;
    const std::string say = "Finishing", logs = std::string(kSystem) + "/var/log";
    return {run(say, {"/sbin/mount", "-t", "zfs", std::string(install::kPool) + "/var/log", logs}, true),
            run(say, {"/bin/rm", "-f", logs + "/freebsdx-update.log"}, true),
            run(say, {"/sbin/umount", "-f", logs}, true)};
}

// The system put in again beside the old one, from the packages on the recovery partition
// (`packages`: their repository's config folder), as the boot environment `env`; only when all
// of it is there does the computer start from it. Needs open(old, false) before it.
inline std::vector<Step> reinstall(const std::string& env, const std::string& packages) {
    using detail::run;
    if (!goodEnv(env) || packages.empty() || packages.front() != '/') return {};
    const std::string at(kNew), set = kEnvs + "/" + env, pkg = "/usr/local/sbin/pkg";
    std::vector<Step> out;
    std::string say = "Preparing";
    out.push_back(run(say, {"/bin/mkdir", "-p", at}));
    out.push_back(run(say, {"/sbin/zfs", "create", "-o", "mountpoint=/", "-o", "canmount=noauto", set}));
    out.push_back(run(say, {"/sbin/mount", "-t", "zfs", set, at}));
    out.push_back(run(say, {"/bin/mkdir", "-p", at + "/dev", at + "/etc", at + "/boot/lua", at + "/boot/efi", at + "/var/db", at + "/usr/local/etc",
                            at + "/home", at + "/tmp"}));
    out.push_back(run(say, {"/bin/chmod", "1777", at + "/tmp"}));
    out.push_back(run(say, {"/sbin/mount", "-t", "devfs", "devfs", at + "/dev"}));
    detail::keep(out, say, true);                       // (accounts first: the packages add theirs to them, numbers kept)
    say = "Copying FreeBSD-X";
    out.push_back(run(say, {pkg, "--rootdir", at, "--repo-conf-dir", packages, "-o", "IGNORE_OSVERSION=yes", "update", "-f"}));
    const auto install = [&](std::vector<std::string> names, bool may_fail) {
        std::vector<std::string> argv{pkg, "--rootdir", at, "--repo-conf-dir", packages, "-o", "IGNORE_OSVERSION=yes", "install", "-U", "-y"};
        argv.insert(argv.end(), names.begin(), names.end());
        out.push_back(run(say, std::move(argv), may_fail));
    };
    // (FreeBSD before the desktop, whose package's own setup works on that system.)
    install({"FreeBSD-set-base", "FreeBSD-kernel-generic", "pkg"}, false);
    install({"freebsd-x", "freebsd-x-kmod"}, false);
    // Wi-Fi cards' firmware, each alone: a system without one of them is still whole.
    for (const char* fw : {"iwlwifi", "rtw88", "rtw89", "mt76", "ath10k"}) install({"wifi-firmware-" + std::string(fw) + "-kmod"}, true);
    say = "Keeping accounts and settings";
    detail::keep(out, say, true);       // (again: a package may have put its own there)
    say = "Making it start";
    out.push_back(run(say, {"/sbin/umount", at + "/dev"}));
    out.push_back(run(say, {"/sbin/bectl", "-r", kEnvs, "activate", env}));
    return out;
}

// All of it, for the system that starts now (`now`); `fresh`: what a new one is called;
// `snapshot`: the system as it was put in (asInstalled()), and `rc`: the rc.conf now, for a reset.
inline std::vector<Step> stepsFor(const Ask& a, const std::string& now, const std::string& fresh, const std::string& packages, const std::string& snapshot = {},
                                  std::string_view rc = {}) {
    std::vector<Step> out = open(now, a.what == Ask::What::Password), more;
    switch (a.what) {
    case Ask::What::GoBack:    more = goBack(a.env); break;
    case Ask::What::Reinstall: more = reinstall(fresh, packages); break;
    case Ask::What::Check:     more = check(); break;
    case Ask::What::Password:  more = setPassword(a.login, a.hash); break;
    case Ask::What::Copy:      more = openHomes(); break;
    case Ask::What::Reset:     more = reset(fresh, snapshot, rc); break;
    case Ask::What::Erase:     break;                       // (recovery_erase.h's)
    }
    if (out.empty() || more.empty()) return {};
    if (a.what == Ask::What::Reset || a.what == Ask::What::Reinstall)
        for (auto& s : lookAgain()) more.push_back(std::move(s));
    out.insert(out.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
    return out;
}

// After one that failed or was stopped, before close(): the computer starts what it did, and
// of a system half put in nothing stays. (Each may fail: it may not have got that far.)
inline std::vector<Step> undo(const Ask& a, const std::string& now, const std::string& fresh) {
    using detail::run;
    const bool makes = a.what == Ask::What::Reinstall || a.what == Ask::What::Reset || a.what == Ask::What::Erase;
    std::vector<Step> out;
    if (a.what == Ask::What::Check) out.push_back(run("Stopping", {"/sbin/zpool", "scrub", "-s", std::string(install::kPool)}, true));
    if (a.what == Ask::What::GoBack || makes)
        out.push_back(run("Stopping", {"/sbin/bectl", "-r", kEnvs, "activate", now}, true));
    if (makes && goodEnv(fresh) && fresh != now) {
        out.push_back(run("Stopping", {"/sbin/umount", "-f", std::string(kNew) + "/dev"}, true));
        out.push_back(run("Stopping", {"/sbin/umount", "-f", std::string(kNew)}, true));
        out.push_back(run("Stopping", {"/sbin/zfs", "destroy", kEnvs + "/" + fresh}, true));
    }
    return out;
}

// `zpool get -H -o value bootfs`, and `zfs list -H -o name -d 1 -S creation` of the environments.
inline std::string bootEnv(std::string_view bootfs) {
    while (!bootfs.empty() && bootfs.back() == '\n') bootfs.remove_suffix(1);
    if (!bootfs.starts_with(kEnvs + "/")) return {};
    std::string e(bootfs.substr(kEnvs.size() + 1));
    return goodEnv(e) ? e : std::string{};
}
inline std::vector<std::string> envs(std::string_view list) {
    std::vector<std::string> out;
    while (!list.empty()) {
        const size_t nl = list.find('\n');
        if (auto e = bootEnv(list.substr(0, nl)); !e.empty()) out.push_back(std::move(e));
        list = nl == std::string_view::npos ? std::string_view{} : list.substr(nl + 1);
    }
    return out;
}

}  // namespace fbx::xserver::recovery
