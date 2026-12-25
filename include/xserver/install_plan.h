#pragma once

// The installer's plan: the answers from its pages, checked, turned into the
// commands that put FreeBSD-X on a disk. Pure logic, no system calls: xinstalld
// (root, on the live stick only) runs the steps one by one; the tests and the
// dry run only read them. Header-only, like xsessiond_desktop.h.
//
// Why not bsdinstall's scripted mode: with a "zroot" already on some disk it
// opens a dialog nobody sees, and a failed step starts it over without end.
// These are its commands and its layout of file systems, in a list.
//
// Every command is an argv, never a shell line, so no answer can become part of
// a command. Passwords come in as crypt(3) hashes and go to pw on its input.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::install {

inline constexpr uint64_t kMiB = 1024ull * 1024, kGiB = 1024 * kMiB;
inline constexpr uint64_t kSmallestDisk = 16 * kGiB;      // (as sold: 16 GB is less, see fits)
inline constexpr std::string_view kTarget = "/tmp/fbx-target";
inline constexpr std::string_view kPool = "zroot";

struct Disk {
    std::string name;                 // nda0
    std::string model;                // for people: "SAMSUNG MZVLB256"
    uint64_t bytes = 0;
    bool live = false;                // the stick this runs from
    bool in_use = false;              // something on it is mounted, or a pool's
    bool read_only = false;
};

struct Answers {
    std::string disk;                 // Disk::name
    uint64_t disk_bytes = 0;          // ... and its size as it was shown: the same disk still?
    std::string login, full_name;
    std::string password_hash;        // crypt(3), "$6$…"
    bool root_password = false;       // the same one for root (else root has none, and can't sign in)
    std::string hostname = "freebsd-x";
    std::string keyboard = "us";      // XKB layout, and its variant after a colon (us:dvorak)
    std::string locale = "en_US.UTF-8";
    std::string timezone = "UTC";     // Asia/Seoul
    bool clock_local = false;         // the computer's own clock keeps local time (Windows was here)
    uint64_t memory = 0;              // this computer's, for the swap's size
    uint64_t recovery_bytes = 0;      // a partition kept for recovery (0: none)
    std::vector<std::string> drivers{"xdrm", "xdrm_fb"};   // kld_list
    std::string packages;             // the stick's package repository's config folder
    std::vector<std::string> extras;  // more packages from it, by name (Wi-Fi firmware)
};

struct Step {
    enum class Kind : uint8_t { Run, Write };
    Kind kind = Kind::Run;
    std::string say;                  // for the page; steps with the same words are one line
    std::vector<std::string> argv;    // Run: argv[0] an absolute path
    std::string input;                // Run: its standard input (secret: never logged)
    bool may_fail = false;            // Run: nothing's lost if it does
    std::string path, text;           // Write: under the target; the whole file, 0644 root:wheel
};

// ── The answers ──

inline bool plainWord(std::string_view s, std::string_view also) {
    return std::ranges::all_of(s, [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               also.find(c) != std::string_view::npos;
    });
}

// pw(8)'s rules, and small letters, as most programs want; not a name the
// system has already.
inline bool goodLogin(std::string_view s) {
    static constexpr std::array<std::string_view, 33> taken{
        "root", "toor", "daemon", "operator", "bin", "tty", "kmem", "games", "news", "man", "sshd",
        "smmsp", "mailnull", "bind", "unbound", "proxy", "_pflogd", "_dhcp", "uucp", "pop", "auditdistd",
        "www", "ntpd", "_ypldap", "hast", "tests", "nobody", "xgreeter", "messagebus", "avahi", "cups",
        "wheel", "video"};
    if (s.empty() || s.size() > 32 || s[0] < 'a' || s[0] > 'z') return false;
    if (std::ranges::any_of(s, [](char c) { return c >= 'A' && c <= 'Z'; })) return false;
    return plainWord(s, "_-") && std::ranges::find(taken, s) == taken.end();
}

inline bool goodFullName(std::string_view s) {      // (one field of passwd(5); GECOS splits at ',')
    return s.size() <= 120 && std::ranges::none_of(s, [](unsigned char c) {
        return c < 0x20 || c == 0x7f || c == ':' || c == ',' || c == '&'; });
}

inline bool goodHostname(std::string_view s) {
    if (s.empty() || s.size() > 63) return false;
    return plainWord(s, "-") && s.front() != '-' && s.back() != '-';
}

inline bool goodHash(std::string_view s) {          // SHA-512 or SHA-256 crypt only
    return s.size() >= 40 && s.size() <= 200 && (s.starts_with("$6$") || s.starts_with("$5$")) && plainWord(s, "$./=");
}

inline bool goodTimezone(std::string_view s) {      // a path under zoneinfo, and only under it
    return !s.empty() && s.size() <= 64 && plainWord(s, "/_+-") && s.front() != '/' && s.back() != '/' &&
           s.find("//") == std::string_view::npos;
}

inline bool goodDiskName(std::string_view s) {      // nda0, ada1, da0, nvd0, mmcsd0, vtbd0
    static constexpr std::array<std::string_view, 6> kinds{"nda", "ada", "da", "nvd", "mmcsd", "vtbd"};
    return std::ranges::any_of(kinds, [s](std::string_view k) {
        const auto n = s.starts_with(k) ? s.substr(k.size()) : std::string_view{};
        return !n.empty() && n.size() <= 3 && std::ranges::all_of(n, [](char c) { return c >= '0' && c <= '9'; });
    });
}

// Is this partition a sign of Windows? Windows keeps the computer's clock in local time,
// FreeBSD in UTC unless told: an installed system would be hours off until the network
// sets it. Only kinds Windows alone makes: its reserved and recovery partitions (GPT), or
// the NTFS partition a BIOS starts from (a stick of files is "ntfs" too, but never active).
inline bool windowsPartition(std::string_view type, bool active) {
    return type == "ms-reserved" || type == "ms-recovery" || (type == "ntfs" && active);
}

// A 16 GB stick or card holds 14.9 GiB and often a little less.
inline bool fits(uint64_t bytes, uint64_t recovery) { return bytes >= kSmallestDisk * 9 / 10 + recovery; }

// Why this disk can't be chosen ("" if it can): under it, on the disks' page.
inline std::string whyNot(const Disk& d, uint64_t recovery = 0) {
    if (!goodDiskName(d.name)) return "This kind of disk can't be used";
    if (d.live) return "FreeBSD-X is running from this one";
    if (d.in_use) return "In use now";
    if (d.read_only) return "It can only be read";
    if (!fits(d.bytes, recovery)) return "Too small: 16 GB is the least";
    return {};
}

// What's wrong with the answers, in words; empty when they can be installed.
inline std::vector<std::string> problems(const Answers& a, const std::vector<Disk>& disks) {
    std::vector<std::string> out;
    const auto d = std::ranges::find(disks, a.disk, &Disk::name);
    if (a.disk.empty()) out.emplace_back("No disk was chosen");
    else if (d == disks.end()) out.push_back("The disk " + a.disk + " isn't there any more");
    else if (const auto why = whyNot(*d, a.recovery_bytes); !why.empty()) out.push_back(a.disk + ": " + why);
    else if (d->bytes != a.disk_bytes) out.push_back("The disk " + a.disk + " isn't the one that was chosen");
    if (!goodLogin(a.login)) out.emplace_back("The user name needs small letters and digits, a letter first");
    if (!goodFullName(a.full_name)) out.emplace_back("The name can't have : , or &");
    if (!goodHash(a.password_hash)) out.emplace_back("There's no password");
    if (!goodHostname(a.hostname)) out.emplace_back("The computer's name needs letters, digits and - only");
    if (!goodTimezone(a.timezone)) out.emplace_back("No such time zone");
    if (a.keyboard.empty() || a.keyboard.size() > 32 || !plainWord(a.keyboard, "_-:")) out.emplace_back("No such keyboard");
    if (a.locale.empty() || a.locale.size() > 32 || !plainWord(a.locale, "_-.")) out.emplace_back("No such language");
    if (a.packages.empty() || a.packages.front() != '/') out.emplace_back("The packages to install aren't on this stick");
    if (std::ranges::any_of(a.drivers, [](const auto& k) { return k.empty() || !plainWord(k, "_"); }))
        out.emplace_back("No such driver");
    if (a.extras.size() > 64 || std::ranges::any_of(a.extras, [](const auto& p) { return p.empty() || p.size() > 64 || p.front() == '-' || !plainWord(p, "-_."); }))
        out.emplace_back("The stick's list of packages isn't understood");
    return out;
}

// ── The plan ──

// As much as the memory, 2 to 8 GB, and never more than a tenth of the disk.
inline uint64_t swapBytes(uint64_t memory, uint64_t disk) {
    const uint64_t want = std::clamp((memory + kGiB - 1) / kGiB * kGiB, 2 * kGiB, 8 * kGiB);
    return std::max(std::min(want, disk / 10 / kGiB * kGiB), kGiB);
}

inline std::vector<Step> plan(const Answers& a) {
    std::vector<Step> steps;
    std::string say;
    const std::string t(kTarget), pool(kPool), dev = "/dev/" + a.disk;
    const auto run = [&](std::vector<std::string> argv, bool may_fail = false, std::string input = {}) {
        Step s;
        s.say = say; s.argv = std::move(argv); s.may_fail = may_fail; s.input = std::move(input);
        steps.push_back(std::move(s));
    };
    const auto write = [&](std::string path, std::string text) {
        Step s;
        s.kind = Step::Kind::Write;
        s.say = say; s.path = t + std::move(path); s.text = std::move(text);
        steps.push_back(std::move(s));
    };
    const auto mb = [](uint64_t bytes) { return std::to_string(bytes / kMiB) + "m"; };

    say = "Preparing the disk";
    run({"/sbin/gpart", "destroy", "-F", a.disk}, true);                 // (nothing on it yet: fails)
    run({"/sbin/gpart", "create", "-s", "gpt", a.disk});
    int n = 0;
    const auto part = [&](const char* type, const char* label, const std::string& size) {
        std::vector<std::string> v{"/sbin/gpart", "add", "-t", type, "-a", "1m", "-l", label};
        if (!size.empty()) { v.emplace_back("-s"); v.push_back(size); }
        v.push_back(a.disk);
        run(std::move(v));
        return dev + "p" + std::to_string(++n);
    };
    const std::string efi = part("efi", "fbx-efi", "260m");
    part("freebsd-boot", "fbx-boot", "512k");
    const std::string boot_index = std::to_string(n);
    if (a.recovery_bytes > 0) part("freebsd-ufs", "fbx-recovery", mb(a.recovery_bytes));
    const std::string swap = part("freebsd-swap", "fbx-swap", mb(swapBytes(a.memory, a.disk_bytes)));
    const std::string system = part("freebsd-zfs", "fbx-system", "");
    run({"/sbin/gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/gptzfsboot", "-i", boot_index, a.disk});
    run({"/sbin/newfs_msdos", "-F", "32", "-c", "1", "-L", "EFISYS", efi});

    // bsdinstall's layout: boot environments under ROOT, and what should outlive
    // going back to an earlier one (home, logs, mail) outside it.
    run({"/bin/mkdir", "-p", t});
    run({"/sbin/zpool", "create", "-f", "-o", "altroot=" + t, "-o", "ashift=12", "-O", "compression=on", "-O", "atime=off",
         "-m", "none", pool, system});
    const auto fs = [&](std::vector<std::string> options, const char* name) {
        std::vector<std::string> v{"/sbin/zfs", "create"};
        for (auto& o : options) { v.emplace_back("-o"); v.push_back(std::move(o)); }
        v.push_back(pool + name);
        run(std::move(v));
    };
    fs({"mountpoint=none"}, "/ROOT");
    fs({"mountpoint=/"}, "/ROOT/default");
    fs({"mountpoint=/home"}, "/home");
    fs({"mountpoint=/tmp", "exec=on", "setuid=off"}, "/tmp");
    fs({"mountpoint=/usr", "canmount=off"}, "/usr");
    fs({"setuid=off"}, "/usr/ports");
    fs({}, "/usr/src");
    fs({"mountpoint=/var", "canmount=off"}, "/var");
    fs({"exec=off", "setuid=off"}, "/var/audit");
    fs({"exec=off", "setuid=off"}, "/var/crash");
    fs({"exec=off", "setuid=off"}, "/var/log");
    fs({"atime=on"}, "/var/mail");
    fs({"setuid=off"}, "/var/tmp");
    run({"/sbin/zpool", "set", "bootfs=" + pool + "/ROOT/default", pool});
    run({"/bin/chmod", "1777", t + "/tmp", t + "/var/tmp"});
    run({"/bin/mkdir", "-p", t + "/boot/efi", t + "/dev"});
    run({"/sbin/mount", "-t", "msdosfs", efi, t + "/boot/efi"});
    run({"/sbin/mount", "-t", "devfs", "devfs", t + "/dev"});            // (the packages' scripts want it)

    say = "Copying FreeBSD-X";
    const std::string pkg = "/usr/local/sbin/pkg";
    run({pkg, "--rootdir", t, "--repo-conf-dir", a.packages, "-o", "IGNORE_OSVERSION=yes", "update", "-f"});
    // FreeBSD first, the desktop after it: the desktop's package makes the sign-in screen's
    // account, which needs FreeBSD's list of accounts to be there (one run gives no such order).
    const auto install = [&](std::vector<std::string> names) {
        std::vector<std::string> argv{pkg, "--rootdir", t, "--repo-conf-dir", a.packages, "-o", "IGNORE_OSVERSION=yes", "install", "-U", "-y"};
        argv.insert(argv.end(), names.begin(), names.end());
        run(std::move(argv));
    };
    install({"FreeBSD-set-base", "FreeBSD-kernel-generic", "pkg"});
    install({"freebsd-x", "freebsd-x-kmod"});
    if (!a.extras.empty()) install(a.extras);

    say = "Making it start";
    run({"/bin/mkdir", "-p", t + "/boot/efi/EFI/BOOT", t + "/boot/efi/EFI/freebsd"});
    run({"/bin/cp", t + "/boot/loader.efi", t + "/boot/efi/EFI/BOOT/BOOTX64.EFI"});
    run({"/bin/cp", t + "/boot/loader.efi", t + "/boot/efi/EFI/freebsd/loader.efi"});
    // Its own line in the firmware's menu; without one (or started by the BIOS),
    // the firmware finds BOOTX64.EFI.
    run({"/usr/sbin/efibootmgr", "-a", "-c", "-l", t + "/boot/efi/EFI/freebsd/loader.efi", "-L", "FreeBSD-X"}, true);
    write("/etc/fstab", "# Device\tMountpoint\tFStype\tOptions\tDump\tPass\n" +
                            efi + "\t/boot/efi\tmsdosfs\trw\t2\t2\n" + swap + "\tnone\tswap\tsw\t0\t0\n");
    write("/boot/loader.conf", "zfs_load=\"YES\"\n");

    say = "Setting it up";
    std::string klds;
    for (const auto& k : a.drivers) klds += (klds.empty() ? "" : " ") + k;
    write("/etc/rc.conf", "hostname=\"" + a.hostname + "\"\n"
                          "ifconfig_DEFAULT=\"DHCP\"\nbackground_dhclient=\"YES\"\n"
                          "zfs_enable=\"YES\"\nkld_list=\"" + klds + "\"\n"
                          "ntpd_enable=\"YES\"\nntpd_sync_on_start=\"YES\"\n"
                          "xsessiond_enable=\"YES\"\nxsessiond_desktop=\"YES\"\n"
                          "xblued_enable=\"YES\"\nxblued_compositor=\"/usr/local/bin/freebsdx\"\n"
                          "xsessiond_compositor=\"/usr/local/bin/freebsdx\"\n");
    run({"/usr/sbin/tzsetup", "-s", "-C", t, a.timezone});
    if (a.clock_local) write("/etc/wall_cmos_clock", "");     // (its being there is what says so)
    run({"/usr/sbin/pw", "-R", t, "useradd", "-n", a.login, "-c", a.full_name.empty() ? a.login : a.full_name,
         "-G", "wheel,video", "-m", "-M", "0700", "-s", "/bin/sh", "-H", "0"}, false, a.password_hash + "\n");
    // A new FreeBSD's root has an empty password: never left so.
    if (a.root_password) run({"/usr/sbin/pw", "-R", t, "usermod", "-n", "root", "-H", "0"}, false, a.password_hash + "\n");
    else run({"/usr/sbin/pw", "-R", t, "usermod", "-n", "root", "-h", "-"});
    write("/usr/local/etc/freebsdx/first-start", "locale=" + a.locale + "\nkeyboard=" + a.keyboard + "\n");

    say = "Finishing";
    run({"/sbin/umount", t + "/dev"});
    run({"/sbin/umount", t + "/boot/efi"});
    run({"/sbin/zpool", "export", pool});
    return steps;
}

// After a step that failed, or Cancel: let go of the disk. Each may fail.
inline std::vector<std::vector<std::string>> letGo() {
    const std::string t(kTarget);
    return {{"/sbin/umount", "-f", t + "/dev"}, {"/sbin/umount", "-f", t + "/boot/efi"},
            {"/sbin/zpool", "export", "-f", std::string(kPool)}};
}

// The plan in words, for the log and the dry run. No passwords: a step's input
// is only said to be there.
inline std::string describe(const std::vector<Step>& steps) {
    std::string out, last;
    for (const auto& s : steps) {
        if (s.say != last) out += "== " + (last = s.say) + "\n";
        if (s.kind == Step::Kind::Write) { out += "write " + s.path + "\n"; continue; }
        for (size_t i = 0; i < s.argv.size(); ++i) out += (i ? " " : "") + s.argv[i];
        out += s.input.empty() ? "" : "  < (a password)";
        out += s.may_fail ? "  (may fail)\n" : "\n";
    }
    return out;
}

} // namespace fbx::xserver::install
