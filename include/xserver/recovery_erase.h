#pragma once

// "Reset this computer", Remove everything: for giving it away. Two parts, and between them the
// point of no return:
//   blank()       a new system beside today's, from the installer's snapshot, that keeps nobody's
//                 anything; the computer starts it from now on
//   eraseRest()   then everything else in the pool goes, from a new list of what's in it
// and last the free space is overwritten (dropLogs(), overwrite(), overwritten()), with what that
// passes by (recovery_fill.h). The key of an encrypted disk can't be destroyed instead: the new
// system is on that disk too.
//
// eraseRest() keeps what it knows and destroys the rest, whoever made it. So it does nothing at
// all unless the new system is there and holds the snapshot (only then does it need nothing of
// the old one's), and nothing if a single name in the list is odd.

#include "xserver/recovery_plan.h"

namespace fbx::xserver::recovery {

// Says, to the sign-in screen and xsessiond, that nobody uses this computer yet.
inline constexpr std::string_view kNewComputer = "/usr/local/etc/freebsdx/new-computer";

inline std::vector<Step> blank(const std::string& env, const std::string& snapshot) {
    using detail::run;
    if (!goodEnv(env) || snapshot.empty() || asInstalled(snapshot) != snapshot) return {};
    const std::string at(kNew), set = kEnvs + "/" + env, say = "Preparing";
    Step mark;
    mark.kind = Step::Kind::Write;
    mark.say = say; mark.path = at + std::string(kNewComputer);
    return {run(say, {"/bin/mkdir", "-p", at}),
            run(say, {"/sbin/zfs", "clone", "-o", "mountpoint=/", "-o", "canmount=noauto", snapshot, set}),
            run(say, {"/sbin/mount", "-t", "zfs", set, at}),
            // (The boot menu's line for Recovery, made after the snapshot; and the name was somebody's choice.)
            run(say, {"/bin/mkdir", "-p", at + "/boot/lua"}),
            run(say, {"/bin/cp", "-p", std::string(kSystem) + "/boot/lua/local.lua", at + "/boot/lua/"}, true),
            run(say, {"/usr/sbin/sysrc", "-R", at, "hostname=freebsd-x"}),
            mark,
            run("Making it start", {"/sbin/bectl", "-r", kEnvs, "activate", env})};
}

// What Recovery itself, a system of its own, has from whoever used it: networks, logs, and whatever
// its person's folder got since it was made (its mark was the last file written). `logs`: they have
// people's names in them, and say what went wrong if something did.
inline std::vector<Step> forget(bool quick, bool logs) {
    using detail::run;
    const std::string say = "Finishing";
    std::vector<Step> out{run(say, {"/usr/bin/find", "-x", "/home", "-type", "f", "-newer", "/etc/freebsdx-recovery", "-delete"}, true),
                          run(say, {"/bin/rm", "-f", "/etc/wpa_supplicant.conf"}, true)};
    if (logs) out.push_back(run(say, {"/usr/bin/find", "-x", "/var/log", "-type", "f", "-newer", "/etc/freebsdx-recovery", "-exec", "/usr/bin/truncate", "-s", "0", "{}", "+"}, true));
    if (!quick) {
        out.push_back(run(say, {"/bin/dd", "if=/dev/zero", "of=/var/tmp/fill", "bs=1m"}, true));     // (until it's full)
        out.push_back(run(say, {"/bin/rm", "-f", "/var/tmp/fill"}, true));
    }
    return out;
}

namespace detail {
// The installer's file systems that stay, emptied. Of the logs the files stay too, with nothing in
// them: what writes them doesn't make them.
struct Emptied { std::string_view name; bool logs; };
inline constexpr std::array<Emptied, 8> kEmptied{{{"/tmp", false}, {"/usr/ports", false}, {"/usr/src", false}, {"/var/audit", false},
                                                   {"/var/crash", false}, {"/var/log", true}, {"/var/mail", false}, {"/var/tmp", false}}};
// A file system or volume of the pool, or a snapshot of one, as zfs(8) takes them; no option, no way out.
inline bool goodSet(std::string_view s) {
    const std::string_view pool = install::kPool;
    if (s.size() > 255 || !s.starts_with(pool) || (s.size() > pool.size() && s[pool.size()] != '/' && s[pool.size()] != '@')) return false;
    const size_t snap = s.find('@');
    const std::string_view set = s.substr(0, snap);
    if (snap != std::string_view::npos && (snap + 1 == s.size() || s.find_first_of("@/%,", snap + 1) != std::string_view::npos)) return false;
    if (set.ends_with('/') || set.find("//") != std::string_view::npos) return false;
    return std::ranges::all_of(s, [](unsigned char c) { return c >= 0x20 && c != 0x7f && c != '#' && c != '%' && c != ','; });
}
}  // namespace detail

// `list`: `zfs list -H -t filesystem,volume,snapshot -o name -r zroot`, after blank().
inline std::vector<Step> eraseRest(std::string_view list, const std::string& env) {
    using detail::run;
    const std::string pool(install::kPool), ours = kEnvs + "/" + env, snapshot = ours + "@" + std::string(install::kAsInstalled);
    if (!goodEnv(env)) return {};
    std::vector<std::string> sets, snaps;
    while (!list.empty()) {
        const size_t nl = list.find('\n');
        const std::string_view l = list.substr(0, nl);
        list = nl == std::string_view::npos ? std::string_view{} : list.substr(nl + 1);
        if (l.empty()) continue;
        if (!detail::goodSet(l)) return {};
        (l.find('@') == std::string_view::npos ? sets : snaps).emplace_back(l);
    }
    const auto has = [](const std::vector<std::string>& v, const std::string& s) { return std::ranges::find(v, s) != v.end(); };
    if (!has(sets, ours) || !has(snaps, snapshot)) return {};

    const auto stays = [&](const std::string& s) {
        return s == pool || s == kEnvs || s == ours || s == pool + "/usr" || s == pool + "/var" ||
               std::ranges::any_of(detail::kEmptied, [&](const auto& e) { return s == pool + std::string(e.name); });
    };
    const auto within = [](const std::string& s, const std::string& of) { return s.starts_with(of + "/") || s.starts_with(of + "@"); };
    std::string say = "Erasing";
    std::vector<Step> out;
    std::vector<std::string> gone;                       // the outermost of what goes: the rest is in them
    std::ranges::sort(sets);
    for (const auto& s : sets) {
        if (stays(s) || std::ranges::any_of(gone, [&](const auto& g) { return within(s, g); })) continue;
        gone.push_back(s);
        // (-R: with what was copied from it. That may have been one of the others: gone already is no fault,
        // as what's left is looked for at the end.)
        out.push_back(run(say, {"/sbin/zfs", "destroy", "-R", "-f", s}, true));
    }
    for (const auto& s : snaps)
        if (s != snapshot && !std::ranges::any_of(gone, [&](const auto& g) { return within(s, g); }))
            out.push_back(run(say, {"/sbin/zfs", "destroy", "-R", "-f", s}, true));
    // People's folders: the file system is a new one.
    out.push_back(run(say, {"/sbin/zfs", "create", "-o", "mountpoint=/home", pool + "/home"}));
    const std::string at(kSystem);
    for (const auto& e : detail::kEmptied) {
        const std::string s = pool + std::string(e.name);
        if (!has(sets, s)) continue;
        out.push_back(run(say, {"/sbin/mount", "-t", "zfs", s, at}));
        if (e.logs) {
            out.push_back(run(say, {"/usr/bin/find", "-x", at, "-type", "f", "-name", "*.[0-9]*", "-delete"}));
            // (Its writer makes this one; emptied, it would say that updates were just looked for.)
            out.push_back(run(say, {"/usr/bin/find", "-x", at, "-type", "f", "-name", "freebsdx-update.log", "-delete"}));
            out.push_back(run(say, {"/usr/bin/find", "-x", at, "-type", "f", "-exec", "/usr/bin/truncate", "-s", "0", "{}", "+"}));
        } else {
            out.push_back(run(say, {"/usr/bin/find", "-x", at, "-mindepth", "1", "-delete"}));
        }
        out.push_back(run(say, {"/sbin/umount", at}));
    }
    // What was in memory, on a disk that isn't encrypted (it ends when the partition does).
    out.push_back(run(say, {"/bin/dd", "if=/dev/zero", "of=/dev/gpt/fbx-swap", "bs=1m"}, true));
    return out;
}

// Whether every name in the list is one it can work with: asked before anything is done.
inline bool canErase(std::string_view list) {
    bool any = false;
    while (!list.empty()) {
        const size_t nl = list.find('\n');
        const std::string_view l = list.substr(0, nl);
        list = nl == std::string_view::npos ? std::string_view{} : list.substr(nl + 1);
        if (l.empty()) continue;
        if (!detail::goodSet(l)) return false;
        any = true;
    }
    return any;
}

// Whether eraseRest() left nothing: only what stays, in the list made after it.
inline bool erased(std::string_view list, const std::string& env) {
    std::vector<std::string> want{std::string(install::kPool), kEnvs, kEnvs + "/" + env, kEnvs + "/" + env + "@" + std::string(install::kAsInstalled),
                                  std::string(install::kPool) + "/usr", std::string(install::kPool) + "/var", std::string(install::kPool) + "/home"};
    for (const auto& e : detail::kEmptied) want.push_back(std::string(install::kPool) + std::string(e.name));
    bool ours = false;
    while (!list.empty()) {
        const size_t nl = list.find('\n');
        const std::string_view l = list.substr(0, nl);
        list = nl == std::string_view::npos ? std::string_view{} : list.substr(nl + 1);
        if (l.empty()) continue;
        if (std::ranges::find(want, l) == want.end()) return false;
        ours = ours || l == want[3];
    }
    return ours;
}

// A file system that was written to keeps one block of its log for the next time (up to 128 KB,
// in use as far as the pool knows), with whatever was in that place before: the overwriting
// would pass it by. Opened while the logs aren't to be replayed, it gives that block back; and
// closed while nothing waits for the disk (sync), it doesn't take another.
// `list`: as eraseRest()'s, made after it.
inline std::vector<Step> dropLogs(std::string_view list, const std::string& env) {
    using detail::run;
    if (!goodEnv(env)) return {};
    const std::string say = "Erasing", pool(install::kPool), at(kSystem), lines = "\n" + std::string(list) + "\n";
    const auto there = [&](const std::string& s) { return lines.find("\n" + s + "\n") != std::string::npos; };
    if (!there(kEnvs + "/" + env)) return {};
    const auto replay = [&](const char* off) { return run(say, {"/sbin/sysctl", std::string("vfs.zfs.zil.replay_disable=") + off}); };
    std::vector<std::string> sets{kEnvs + "/" + env};
    for (const auto& e : detail::kEmptied) sets.push_back(pool + std::string(e.name));
    std::vector<Step> out{run(say, {"/sbin/zfs", "set", "sync=disabled", pool}), replay("1")};
    for (const auto& s : sets) {
        if (!there(s)) continue;
        out.push_back(run(say, {"/sbin/mount", "-t", "zfs", s, at}));
        out.push_back(run(say, {"/sbin/umount", at}));
    }
    out.push_back(replay("0"));
    out.push_back(run(say, {"/sbin/zfs", "inherit", "sync", pool}));
    return out;
}

// All that's free now written over: once what was destroyed is really free (some groups of
// changes later), and also where an earlier overwriting has been.
inline std::vector<Step> overwrite() {
    using detail::run;
    const std::string say = "Overwriting what was erased", pool(install::kPool);
    std::vector<Step> out{run(say, {"/sbin/zpool", "wait", "-t", "free", pool})};
    for (int i = 0; i < 4; ++i) out.push_back(run(say, {"/sbin/zpool", "sync", pool}));
    out.push_back(run(say, {"/sbin/zpool", "initialize", "-u", pool}, true));       // (never done: fails)
    out.push_back(run(say, {"/sbin/zpool", "initialize", pool}));
    return out;
}
// Around what's written to the closed pool (recovery_fill.h). After it every block is read once.
inline std::vector<Step> shutPool() { return {detail::run("Overwriting what was erased", {"/sbin/zpool", "export", std::string(install::kPool)})}; }
inline std::vector<Step> openPool() {
    const std::string say = "Checking the disk", pool(install::kPool);
    return {detail::run(say, {"/sbin/zpool", "import", "-f", "-N", "-R", std::string(kSystem), pool}),
            detail::run(say, {"/sbin/zpool", "scrub", "-w", pool})};
}
// How far, from `zpool status -i zroot`: "(12% initialized, started at …)", "(100% initialized, completed at …)".
struct Overwritten { bool over = false, going = false; int percent = 0; };
inline Overwritten overwritten(std::string_view status) {
    Overwritten o;
    const size_t end = status.find("% initialized, ");
    if (end == std::string_view::npos) return o;
    size_t from = end;
    while (from > 0 && std::isdigit(static_cast<unsigned char>(status[from - 1]))) --from;
    (void)std::from_chars(status.data() + from, status.data() + end, o.percent);
    const std::string_view what = status.substr(end + 15);
    o.over = what.starts_with("completed");
    o.going = what.starts_with("started");
    o.percent = o.over ? 100 : std::clamp(o.percent, 0, 99);
    return o;
}

}  // namespace fbx::xserver::recovery
