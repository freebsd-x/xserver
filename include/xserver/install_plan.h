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
#include <optional>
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
    std::string serial;               // tells two of the same model apart ("": it has none)
    bool usb = false;                 // a drive that's plugged in: see Answers::mark
};

// A disk's model or serial number as it's shown, sent and compared: plain letters, no longer
// than the messages carry (InstallDiskPage), and the same each time.
inline constexpr size_t kModelMost = 55, kSerialMost = 47;
inline std::string diskWords(std::string_view s, size_t most) {
    std::string out;
    for (const char c : s) out += c > 0x20 && c < 0x7f ? c : ' ';
    const size_t from = std::min(out.find_first_not_of(' '), out.size());
    out = out.substr(from, most);
    out.erase(out.find_last_not_of(' ') + 1);
    return out;
}

// /tmp is in memory (it was a dataset on the disk, emptied at each start: 345,000 files took the
// iMac's start minutes, 2026-12-31): a quarter of the memory, at least 512 MB and at most 2 GB, so
// one program can't fill the memory with it. What's big and kept goes in /var/tmp.
inline std::string tmpSize(uint64_t memory) {
    const uint64_t mb = std::clamp<uint64_t>(memory / 4 / (1024 * 1024), 512, 2048);
    return std::to_string(mb) + "m";
}

struct Answers {
    std::string disk;                 // Disk::name
    uint64_t disk_bytes = 0;          // ... and its size, model and serial number as they were
    std::string disk_model, disk_serial;    // shown: the same disk still?
    std::string login, full_name;
    std::string password_hash;        // crypt(3), "$6$…"
    std::string disk_password;        // the system's partition encrypted with this (empty: it isn't)
    bool root_password = false;       // the same one for root (else root has none, and can't sign in)
    std::string hostname = "freebsd-x";
    std::string keyboard = "us";      // XKB layout, and its variant after a colon (us:dvorak)
    std::string locale = "en_US.UTF-8";
    std::string timezone = "UTC";     // Asia/Seoul
    bool clock_local = false;         // the computer's own clock keeps local time (said, or Windows was here)
    uint64_t memory = 0;              // this computer's, for the swap's size
    uint64_t recovery_bytes = 0;      // a partition kept for recovery (0: none)
    std::vector<std::string> drivers{"xdrm", "xdrm_fb"};   // kld_list
    std::string packages;             // the stick's package repository's config folder
    std::vector<std::string> extras;  // more packages from it, by name (Wi-Fi firmware)
    // For a USB drive: what its names end with ("3f9a01c2"), made up for this one. It's plugged into
    // computers that have a system of their own, maybe FreeBSD-X too, and the kernel finds the system
    // to start by the pool's name alone: with two of one name it could take the wrong one, on
    // either's start. Its partitions are found by name as well: which da it is changes. The
    // computer's own list of what it starts is left as it is, and there's no Recovery, which finds
    // the system by its name too. Empty: a disk of the computer's own.
    std::string mark;
    std::string pool() const { return mark.empty() ? std::string(kPool) : "fbxusb" + mark; }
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

// ── The graphics driver ──

// kld_list for a display chip (its PCI numbers; 0: none found). Our Intel driver where it is
// proven, on Kaby Lake (59xx: 7th generation, and the 8th's UHD 620); the plain one draws on
// what the firmware set up, on any other. It comes after the Intel one, too: it takes the
// screen if that one can't, and steps aside if it can.
inline std::vector<std::string> driversFor(uint32_t vendor, uint32_t device) {
    if (vendor == 0x8086 && (device >> 8) == 0x59) return {"xdrm", "xdrm_intel", "xdrm_fb"};
    return {"xdrm", "xdrm_fb"};
}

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

// The mark of a USB drive: small letters and digits, as the kernel's names for partitions and pools take.
inline bool goodMark(std::string_view s) {
    return s.size() == 8 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// Why this disk can't be chosen ("" if it can): under it, on the disks' page. usb_only: the stick
// was made to install on USB drives alone (make-live.sh -U), to try it on a computer that's in use.
inline std::string whyNot(const Disk& d, uint64_t recovery = 0, bool usb_only = false) {
    if (!goodDiskName(d.name)) return "This kind of disk can't be used";
    if (d.live) return "FreeBSD-X is running from this one";
    if (usb_only && !d.usb) return "This stick installs on USB drives only";
    if (d.in_use) return "In use now";
    if (d.read_only) return "It can only be read";
    if (!fits(d.bytes, recovery)) return "Too small: 16 GB is the least";
    return {};
}

// What's wrong with the answers, in words; empty when they can be installed.
// What the loader asks for when the computer starts: typed there on a US keyboard, whatever the
// person's own is, so only what such a keyboard has. (The loader takes up to 255.)
inline bool goodDiskPassword(std::string_view s) {
    return s.size() >= 8 && s.size() <= 128 && std::ranges::all_of(s, [](char c) { return c >= 0x20 && c <= 0x7e; });
}

// "current\nnew", for a disk that's encrypted already.
struct DiskPasswordChange { std::string_view current, next; };
inline std::optional<DiskPasswordChange> readDiskPasswordChange(std::string_view arg) {
    const auto nl = arg.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;
    const DiskPasswordChange c{arg.substr(0, nl), arg.substr(nl + 1)};
    return goodDiskPassword(c.current) && goodDiskPassword(c.next) ? std::optional(c) : std::nullopt;
}

inline std::vector<std::string> problems(const Answers& a, const std::vector<Disk>& disks, bool usb_only = false) {
    std::vector<std::string> out;
    const auto d = std::ranges::find(disks, a.disk, &Disk::name);
    if (a.disk.empty()) out.emplace_back("No disk was chosen");
    else if (d == disks.end()) out.push_back("The disk " + a.disk + " isn't there any more");
    else if (const auto why = whyNot(*d, a.recovery_bytes, usb_only); !why.empty()) out.push_back(a.disk + ": " + why);
    else if (d->bytes != a.disk_bytes || d->model != a.disk_model || d->serial != a.disk_serial) out.push_back("The disk " + a.disk + " isn't the one that was chosen");
    // (Names of its own on a USB drive, always, and on no other.)
    else if (d->usb ? !goodMark(a.mark) || a.recovery_bytes != 0 : !a.mark.empty()) out.push_back("The disk " + a.disk + " isn't prepared for rightly");
    if (!goodLogin(a.login)) out.emplace_back("The user name needs small letters and digits, a letter first");
    if (!goodFullName(a.full_name)) out.emplace_back("The name can't have : , or &");
    if (!goodHash(a.password_hash)) out.emplace_back("There's no password");
    if (!a.disk_password.empty() && !goodDiskPassword(a.disk_password)) out.emplace_back("The disk's password needs 8 letters or more of a US keyboard");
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

// ── Recovery ──

// Room for a partition to repair the system from: the live stick's own system without its
// packages (1.5 GB), and what a reinstall downloads. A small disk has none.
inline uint64_t recoveryBytes(uint64_t disk) { return disk >= 20'000'000'000 ? 3 * kGiB : 0; }

// What of the live stick's system isn't Recovery's: the packages to install, what its person
// did, what says it's the stick, what is this start's, and what must differ between two systems.
inline constexpr std::array<std::string_view, 14> kNotForRecovery{
    "/usr/local/share/freebsdx-live", "/etc/freebsdx-live", "/etc/rc\\.local.*", "/etc/hostid", "/etc/machine-id", "/etc/ssh/ssh_host_.*",
    "/firstboot", "/home/live/.*", "/var/log/.*", "/var/run/.*", "/var/tmp/.*", "/var/cache/pkg/.*", "/var/crash/.*", "/tmp/.*"};

// ── The plan ──

// As much as the memory, 2 to 8 GB, and never more than a tenth of the disk.
inline uint64_t swapBytes(uint64_t memory, uint64_t disk) {
    const uint64_t want = std::clamp((memory + kGiB - 1) / kGiB * kGiB, 2 * kGiB, 8 * kGiB);
    return std::max(std::min(want, disk / 10 / kGiB * kGiB), kGiB);
}

// The snapshot's name. (Going back to an earlier version may move it to that one: look for
// the name in all of ROOT.)
inline constexpr std::string_view kAsInstalled = "as-installed";

inline std::vector<Step> plan(const Answers& a) {
    std::vector<Step> steps;
    std::string say;
    const std::string t(kTarget), pool = a.pool(), dev = "/dev/" + a.disk;
    const bool usb = !a.mark.empty();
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
    // The numbers matter: the loader starts the first partition, by number, that has a system on
    // it. So Recovery's comes after the system's, wherever it lies on the disk (before it, so that
    // the system has all the rest), and is started by itself only when there is no system to start.
    const auto part = [&](int n, const char* type, const std::string& label, const std::string& size) {
        std::vector<std::string> v{"/sbin/gpart", "add", "-i", std::to_string(n), "-t", type, "-a", "1m", "-l", label + (usb ? "-" + a.mark : std::string{})};
        if (!size.empty()) { v.emplace_back("-s"); v.push_back(size); }
        v.push_back(a.disk);
        run(std::move(v));
        return dev + "p" + std::to_string(n);
    };
    const std::string efi = part(1, "efi", "fbx-efi", "260m");
    part(2, "freebsd-boot", "fbx-boot", "512k");
    const std::string recovery = a.recovery_bytes > 0 ? part(5, "freebsd-ufs", "fbx-recovery", mb(a.recovery_bytes)) : "";
    const std::string swap = part(3, "freebsd-swap", "fbx-swap", mb(swapBytes(a.memory, a.disk_bytes)));
    const std::string raw = part(4, "freebsd-zfs", "fbx-system", "");
    // Encrypted (GELI): the loader asks for the password (-g; -d: a * for each letter), and hands it to the kernel, which
    // opens it before anything is mounted (-b). No copy of its keys is left on the stick (-B none).
    // The programs that start it are on it too; what isn't: the loader, Recovery, and nothing else.
    const bool locked = !a.disk_password.empty();
    const std::string system = raw + (locked ? ".eli" : "");
    // What was there may have been encrypted, and says so in its last sector: left there, the
    // loader would ask for a password that nobody knows.
    for (const auto& p : {swap, raw}) run({"/sbin/geli", "clear", p}, true);
    if (locked) {
        run({"/sbin/kldload", "-n", "aesni"}, true);                     // (much faster, where the processor has it)
        run({"/sbin/geli", "init", "-b", "-g", "-d", "-B", "none", "-e", "AES-XTS", "-l", "256", "-s", "4096", "-J", "-", raw}, false, a.disk_password + "\n");
        run({"/sbin/geli", "attach", "-j", "-", raw}, false, a.disk_password + "\n");
    }
    run({"/sbin/gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/gptzfsboot", "-i", "2", a.disk});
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
    run({"/bin/mkdir", "-p", t + "/tmp"});                                  // (in memory: fstab's tmpfs)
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
    // (Not for a USB drive: the computer it's plugged into keeps starting what it did, and the
    // drive is picked in the firmware's own menu, on any computer.)
    if (!usb) run({"/usr/sbin/efibootmgr", "-a", "-c", "-l", t + "/boot/efi/EFI/freebsd/loader.efi", "-L", "FreeBSD-X"}, true);
    // (A USB drive's by their names: it was da1 beside the stick, and is da0 without it.)
    // (The EFI partition is only written by an update of the loader: one that can't be checked or mounted, after
    // a drive was pulled out say, must not keep the system from starting. failok: said in the log, and gone on.)
    write("/etc/fstab", "# Device\tMountpoint\tFStype\tOptions\tDump\tPass\n" +
                            (usb ? "/dev/gpt/fbx-efi-" + a.mark : efi) + "\t/boot/efi\tmsdosfs\trw,failok\t2\t2\n" +
                            (usb ? "/dev/gpt/fbx-swap-" + a.mark : swap) + (locked ? ".eli" : "") +    // (a new key at each start)
                            "\tnone\tswap\tsw\t0\t0\n" +
                            "tmpfs\t/tmp\ttmpfs\trw,mode=1777,nosuid,size=" + tmpSize(a.memory) + "\t0\t0\n");
    // (Intel: its 3D engine on; the panel's link the driver's own, which sleep needs.)
    const bool intel = std::ranges::find(a.drivers, "xdrm_intel") != a.drivers.end();
    // One name for each partition, as FreeBSD's installer has it. With the names by the disk's serial number
    // (diskid/…) ZFS may open the system by one of those, and all the disk's other names go: fstab's too.
    // The boot menu for 2 seconds, not FreeBSD's 10: there to be stopped, but not waited on.
    write("/boot/loader.conf", std::string("autoboot_delay=\"2\"\nzfs_load=\"YES\"\nkern.geom.label.disk_ident.enable=\"0\"\nkern.geom.label.gptid.enable=\"0\"\n") + (locked ? "geom_eli_load=\"YES\"\naesni_load=\"YES\"\n" : "") +
          (intel ? "hw.xdrm_intel.gt=\"1\"\nhw.xdrm_intel.panel_off=\"1\"\n" : "") +
          (usb ? "kern.cam.boot_delay=\"10000\"\n" : ""));     // (ms: a USB drive is found late, and nothing waits for a pool)

    say = "Setting it up";
    std::string klds;
    for (const auto& k : a.drivers) klds += (klds.empty() ? "" : " ") + k;
    write("/etc/rc.conf", "hostname=\"" + a.hostname + "\"\n"
                          "ifconfig_DEFAULT=\"DHCP\"\nbackground_dhclient=\"YES\"\n"
                          "freebsdx_wifi_enable=\"YES\"\n"
                          "zfs_enable=\"YES\"\nkld_list=\"" + klds + "\"\n"
                          "ntpd_enable=\"YES\"\nntpd_sync_on_start=\"YES\"\n"
                          "xsessiond_enable=\"YES\"\nxsessiond_desktop=\"YES\"\n"
                          "xblued_enable=\"YES\"\nxblued_compositor=\"/usr/local/bin/freebsdx\"\n"
                          "xsessiond_compositor=\"/usr/local/bin/freebsdx\"\n");
    // A new FreeBSD's root has an empty password: never left so.
    run({"/usr/sbin/pw", "-R", t, "usermod", "-n", "root", "-h", "-"});
    // The system as it was installed, for "Reset this computer". Before anybody's account is
    // in it: what a reset for giving the computer away goes back to holds no one's password.
    run({"/sbin/zfs", "snapshot", pool + "/ROOT/default@" + std::string(kAsInstalled)});
    run({"/usr/sbin/tzsetup", "-s", "-C", t, a.timezone});
    if (a.clock_local) write("/etc/wall_cmos_clock", "");     // (its being there is what says so)
    run({"/usr/sbin/pw", "-R", t, "useradd", "-n", a.login, "-c", a.full_name.empty() ? a.login : a.full_name,
         "-G", "wheel,video", "-m", "-M", "0700", "-s", "/bin/sh", "-H", "0"}, false, a.password_hash + "\n");
    if (a.root_password) run({"/usr/sbin/pw", "-R", t, "usermod", "-n", "root", "-H", "0"}, false, a.password_hash + "\n");
    write("/usr/local/etc/freebsdx/first-start", "locale=" + a.locale + "\nkeyboard=" + a.keyboard + "\n");

    if (a.recovery_bytes > 0) {
        // The system this runs from, copied. The file that says it's Recovery is written last:
        // the boot menu offers nothing that isn't whole.
        say = "Making the recovery partition";
        const std::string at = t + "/mnt", home = "/mnt/home/live";
        run({"/sbin/newfs", "-U", "-L", "FBXRECOVERY", recovery});
        run({"/bin/mkdir", "-p", at, t + "/boot/lua"});
        run({"/sbin/mount", "-t", "ufs", recovery, at});
        std::vector<std::string> copy{"/bin/pax", "-rw", "-X", "-pe"};
        for (const auto no : kNotForRecovery) { copy.emplace_back("-s"); copy.push_back("|^" + std::string(no) + "$||"); }
        // (A folder left out, and all that's in it.)
        copy.emplace_back("-s"); copy.push_back("|^" + std::string(kNotForRecovery[0]) + "/.*||");
        copy.emplace_back("/"); copy.push_back(at);
        run(std::move(copy));
        run({"/bin/mkdir", "-p", at + "/var/run/dhclient", at + "/var/run/wpa_supplicant", at + "/var/run/ppp", at + "/var/run/dbus"});
        write("/mnt/etc/fstab", "/dev/gpt/fbx-recovery\t/\tufs\trw,noatime\t1\t1\ntmpfs\t/tmp\ttmpfs\trw,mode=1777\t0\t0\n");
        write("/mnt/boot/loader.conf", "vfs.root.mountfrom=\"ufs:/dev/gpt/fbx-recovery\"\n");
        write("/mnt/etc/rc.conf", "hostname=\"recovery\"\nifconfig_DEFAULT=\"DHCP\"\nbackground_dhclient=\"YES\"\nfreebsdx_wifi_enable=\"YES\"\n"
                                  "kld_list=\"" + klds + "\"\nsendmail_enable=\"NONE\"\n"
                                  "xsessiond_enable=\"YES\"\nxsessiond_desktop=\"YES\"\n"
                                  "xsessiond_compositor=\"/usr/local/bin/freebsdx\"\nxsessiond_autologin=\"live\"\n");
        // Its person's desktop: Recovery opens by itself, in the language and with the keys chosen.
        const size_t colon = a.keyboard.find(':');
        write(home + "/.config/freebsd-x/config", "screenlock.enabled=0\nscreenlock.timeout=0\n"
              "shell.pinned=com.freebsdx.recovery,com.freebsdx.files,com.freebsdx.browser,com.freebsdx.settings\n"
              "keymap.layout=" + a.keyboard.substr(0, colon) + "\nkeymap.variant=" +
              (colon == std::string::npos ? std::string{} : a.keyboard.substr(colon + 1)) + "\n");
        write(home + "/.config/autostart/freebsdx-com.freebsdx.recovery.desktop", "[Desktop Entry]\nType=Application\nName=Recovery\n"
              "Exec=/usr/local/bin/recovery\nX-FreeBSDX-App=com.freebsdx.recovery\n");
        write(home + "/.local/share/freebsdx/desktop/locale", a.locale + "\n");
        run({"/usr/sbin/chown", "-R", "live:live", t + home});
        run({"/bin/chmod", "0700", t + home + "/.config", t + home + "/.config/freebsd-x"});
        // Nobody's password is known there: the live stick's is no secret.
        run({"/usr/sbin/pw", "-R", at, "usermod", "-n", "live", "-h", "-"});
        run({"/usr/sbin/pw", "-R", at, "usermod", "-n", "root", "-h", "-"});
        run({"/usr/sbin/tzsetup", "-s", "-C", at, a.timezone});        // (Recovery's clock, the same way)
        if (a.clock_local) write("/mnt/etc/wall_cmos_clock", "");
        write("/mnt/etc/freebsdx-recovery", "");
        run({"/sbin/umount", at});
        // The boot menu's line for it, and Recovery by itself when the system didn't come up twice.
        run({"/bin/cp", t + "/usr/local/share/freebsdx/boot/local.lua", t + "/boot/lua/local.lua"});
    }

    say = "Finishing";
    run({"/sbin/umount", t + "/dev"});
    run({"/sbin/umount", t + "/boot/efi"});
    run({"/sbin/zpool", "export", pool});
    if (locked) run({"/sbin/geli", "detach", system});
    return steps;
}

// After a step that failed, or Cancel: let go of the disk. Each may fail.
inline std::vector<std::vector<std::string>> letGo(const Answers& a = {}) {
    const std::string t(kTarget);
    std::vector<std::vector<std::string>> out{{"/sbin/umount", "-f", t + "/mnt"}, {"/sbin/umount", "-f", t + "/dev"}, {"/sbin/umount", "-f", t + "/boot/efi"},
            {"/sbin/zpool", "export", "-f", a.pool()}};
    if (!a.disk_password.empty()) out.push_back({"/sbin/geli", "detach", "-f", "/dev/" + a.disk + "p4.eli"});
    return out;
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
