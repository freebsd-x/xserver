// The installer's plan (install_plan.h): which disks and answers are refused,
// and that the commands only ever touch the chosen disk, in an order that works,
// with no password in anything that is logged.

#include "xserver/install_plan.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::install;

namespace {

const std::string kHash = "$6$abcdefgh$" + std::string(86, 'x');

std::vector<Disk> disks() {
    return {{.name = "nda0", .model = "SAMSUNG", .bytes = 256 * kGiB, .serial = "S4AA"},
            {.name = "da0", .model = "The stick", .bytes = 32 * kGiB, .live = true},
            {.name = "ada1", .model = "Old", .bytes = 500 * kGiB, .in_use = true},
            {.name = "da1", .model = "Card", .bytes = 8 * kGiB},
            {.name = "da2", .model = "Locked", .bytes = 64 * kGiB, .read_only = true}};
}

Answers good() {
    Answers a;
    a.disk = "nda0"; a.disk_bytes = 256 * kGiB; a.disk_model = "SAMSUNG"; a.disk_serial = "S4AA"; a.login = "sam"; a.full_name = "Sam Lee";
    a.password_hash = kHash; a.timezone = "Asia/Seoul"; a.memory = 8 * kGiB; a.packages = "/usr/local/share/fbx-live/repos";
    return a;
}

std::string line(const Step& s) {
    std::string out;
    for (const auto& w : s.argv) out += w + " ";
    return out;
}

int at(const std::vector<Step>& p, const std::string& what, size_t from = 0) {
    for (size_t i = from; i < p.size(); ++i)
        if (line(p[i]).find(what) != std::string::npos || p[i].path.find(what) != std::string::npos) return int(i);
    return -1;
}

TEST(InstallPlan, GoodAnswersAreTaken) { EXPECT_TRUE(problems(good(), disks()).empty()); }

TEST(InstallPlan, NeverTheWrongDisk) {
    for (const char* d : {"", "da0", "ada1", "da1", "da2", "nda7", "../nda0", "nda0p1", "cd0", "md0"}) {
        Answers a = good();
        a.disk = d;
        for (const auto& k : disks()) if (k.name == d) { a.disk_bytes = k.bytes; a.disk_model = k.model; a.disk_serial = k.serial; }
        EXPECT_EQ(problems(a, disks()).size(), 1u) << d;
    }
    Answers a = good();
    a.disk_bytes = 128 * kGiB;                       // unplugged, and another one took its name
    EXPECT_EQ(problems(a, disks()).size(), 1u);
    // Or another of the same size, or even its twin: told by the model and the serial number.
    for (const auto& [model, serial] : {std::pair{"SAMSUNG", "S4AB"}, {"SAMSUNG", ""}, {"OTHER", "S4AA"}, {"", ""}}) {
        a = good(); a.disk_model = model; a.disk_serial = serial;
        EXPECT_EQ(problems(a, disks()), std::vector<std::string>{"The disk nda0 isn't the one that was chosen"}) << model << " " << serial;
    }
    EXPECT_EQ(whyNot(disks()[1]), "FreeBSD-X is running from this one");
    EXPECT_EQ(whyNot(disks()[0]), "");
    EXPECT_EQ(whyNot({.name = "da3", .model = "", .bytes = 15'931'539'456}), "");      // a 16 GB stick
    EXPECT_NE(whyNot({.name = "da3", .model = "", .bytes = 15'931'539'456}, 2 * kGiB), "");   // no room left for recovery
}

// A USB drive, installed from a computer whose own system (FreeBSD's "zroot", or FreeBSD-X) must
// neither be touched nor be mistaken for the drive's.
Answers onUsb() {
    Answers a = good();
    a.disk = "da3"; a.disk_bytes = 64 * kGiB; a.disk_model = "Portable"; a.disk_serial = "P1"; a.mark = "3f9a01c2";
    return a;
}
const Disk kPortable{.name = "da3", .model = "Portable", .bytes = 64 * kGiB, .serial = "P1", .usb = true};

TEST(InstallPlan, AUsbDriveHasNamesOfItsOwn) {
    EXPECT_TRUE(problems(onUsb(), {kPortable}).empty());
    for (const char* secret : {"", "a password"}) {
        Answers a = onUsb();
        a.disk_password = secret;
        const auto p = plan(a);
        for (const auto& s : p) {
            EXPECT_EQ(line(s).find("efibootmgr"), std::string::npos);
            // Not one name another installed system has: not the pool's, not a partition's.
            for (const auto& w : s.argv) {
                EXPECT_EQ(w.find("zroot"), std::string::npos) << line(s);
                if (w.starts_with("fbx-")) { EXPECT_TRUE(w.ends_with("-3f9a01c2")) << w; }
            }
            EXPECT_EQ(s.text.find("zroot"), std::string::npos) << s.path;
            EXPECT_EQ(line(s).find("nda0"), std::string::npos) << line(s);
        }
        EXPECT_NE(at(p, "zpool create"), -1);
        EXPECT_NE(line(p[at(p, "zpool set")]).find("bootfs=fbxusb3f9a01c2/ROOT/default fbxusb3f9a01c2"), std::string::npos);
        // Found by name: it's another da without the stick beside it.
        const std::string fstab = p[at(p, "/etc/fstab")].text, eli = *secret ? ".eli" : "";
        EXPECT_NE(fstab.find("/dev/gpt/fbx-efi-3f9a01c2\t/boot/efi\tmsdosfs\trw,failok\t2\t2\n"), std::string::npos) << fstab;
        EXPECT_NE(fstab.find("/dev/gpt/fbx-swap-3f9a01c2" + eli + "\tnone\tswap"), std::string::npos) << fstab;
        EXPECT_EQ(fstab.find("/dev/da"), std::string::npos) << fstab;
        EXPECT_NE(p[at(p, "/boot/loader.conf")].text.find("kern.cam.boot_delay"), std::string::npos);
        EXPECT_NE(at(p, "BOOTX64.EFI"), -1);                     // (how the firmware finds it)
    }
    bool ours = false;                                           // let go of by its own name, too
    for (const auto& c : letGo(onUsb())) for (const auto& w : c) { EXPECT_NE(w, "zroot"); ours = ours || w == "fbxusb3f9a01c2"; }
    EXPECT_TRUE(ours);
    // The computer's own disk is as it always was.
    const auto p = plan(good());
    EXPECT_NE(at(p, "efibootmgr"), -1);
    EXPECT_NE(at(p, "bootfs=zroot/ROOT/default zroot"), -1);
    EXPECT_NE(at(p, "-l fbx-system "), -1);
    EXPECT_EQ(p[at(p, "/boot/loader.conf")].text.find("kern.cam.boot_delay"), std::string::npos);
    // The boot menu is there to be stopped, for 2 seconds, not FreeBSD's 10 (either disk).
    for (const auto& a : {good(), onUsb()})
        EXPECT_NE(plan(a)[at(plan(a), "/boot/loader.conf")].text.find("autoboot_delay=\"2\"\n"), std::string::npos);
    // On either, no second set of names for its partitions, which takes the first one away.
    for (const auto& a : {good(), onUsb()}) {
        const auto s = plan(a);
        for (const char* off : {"kern.geom.label.disk_ident.enable=\"0\"\n", "kern.geom.label.gptid.enable=\"0\"\n"})
            EXPECT_NE(s[at(s, "/boot/loader.conf")].text.find(off), std::string::npos) << off;
    }
}

TEST(InstallPlan, NoMixingOfTheTwo) {
    for (const char* mark : {"", "3f9a01c", "3F9A01C2", "3f9a01c2 ", "../../aa", "zzzzzzzz"}) {
        Answers a = onUsb();
        a.mark = mark;
        EXPECT_EQ(problems(a, {kPortable}).size(), 1u) << mark;
    }
    Answers a = onUsb();
    a.recovery_bytes = 3 * kGiB;                                 // (Recovery would look for "zroot")
    EXPECT_EQ(problems(a, {kPortable}).size(), 1u);
    a = good();
    a.mark = "3f9a01c2";
    EXPECT_EQ(problems(a, disks()).size(), 1u);
}

TEST(InstallPlan, AStickForUsbDrivesOnly) {
    EXPECT_EQ(whyNot(disks()[0], 0, true), "This stick installs on USB drives only");
    EXPECT_EQ(problems(good(), disks(), true), std::vector<std::string>{"nda0: This stick installs on USB drives only"});
    EXPECT_EQ(whyNot(kPortable, 0, true), "");
    EXPECT_TRUE(problems(onUsb(), {kPortable}, true).empty());
    Disk stick = kPortable;
    stick.live = true;
    EXPECT_NE(whyNot(stick, 0, true), "");                       // never the stick itself
}

TEST(InstallPlan, ModelsAndSerialNumbersAsWords) {
    EXPECT_EQ(diskWords("  S4\tAA\x01 \n", kSerialMost), "S4 AA");
    EXPECT_EQ(diskWords("\xff\xfe", kSerialMost), "");
    EXPECT_EQ(diskWords("", kModelMost), "");
    EXPECT_EQ(diskWords("abc def", 4), "abc");
    EXPECT_EQ(diskWords(std::string(300, 'x'), kSerialMost).size(), kSerialMost);
}

TEST(InstallPlan, AnswersThatCouldDoHarm) {
    for (const char* v : {"", "Sam", "1sam", "root", "operator", "xgreeter", "sam;reboot", "sam lee", "-sam", "a:b", "sam\n", "../x"}) {
        Answers a = good(); a.login = v;
        EXPECT_FALSE(problems(a, disks()).empty()) << v;
    }
    for (const char* v : {"a:b", "x\ny", "Sam,Room 1"}) { Answers a = good(); a.full_name = v; EXPECT_FALSE(problems(a, disks()).empty()) << v; }
    for (const char* v : {"", "-a", "a-", "a.b", "a\"\nroot_x=\"", "$(reboot)"}) { Answers a = good(); a.hostname = v; EXPECT_FALSE(problems(a, disks()).empty()) << v; }
    for (const char* v : {"", "secret", "$1$ab$abcdefghijklmnopqrstuvwxyzabcdefghijklmnopq", "*"}) { Answers a = good(); a.password_hash = v; EXPECT_FALSE(problems(a, disks()).empty()) << v; }
    for (const char* v : {"", "/etc/passwd", "../../etc/passwd", "Asia//Seoul", "Asia/"}) { Answers a = good(); a.timezone = v; EXPECT_FALSE(problems(a, disks()).empty()) << v; }
    for (const char* v : {"", "us;x", "us\nx"}) { Answers a = good(); a.keyboard = v; EXPECT_FALSE(problems(a, disks()).empty()) << v; }
    { Answers a = good(); a.drivers = {"xdrm\"\nx=\""}; EXPECT_FALSE(problems(a, disks()).empty()); }
    { Answers a = good(); a.packages = ""; EXPECT_FALSE(problems(a, disks()).empty()); }
    { Answers a = good(); a.full_name = "이샘"; EXPECT_TRUE(problems(a, disks()).empty()); }
}

TEST(InstallPlan, OnlyTheChosenDisk) {
    for (const auto& s : plan(good())) {
        if (s.kind == Step::Kind::Write) { EXPECT_TRUE(s.path.starts_with(std::string(kTarget) + "/")) << s.path; continue; }
        ASSERT_FALSE(s.argv.empty());
        EXPECT_EQ(s.argv[0][0], '/') << s.argv[0];
        const std::string l = line(s);
        if (s.argv[0] == "/sbin/gpart") EXPECT_EQ(s.argv.back(), "nda0") << l;
        for (const auto& w : s.argv)
            if (w.starts_with("/dev/")) EXPECT_TRUE(w.starts_with("/dev/nda0p")) << l;
        // pw, tzsetup, pkg, cp and mkdir work on the new system, not on the stick's.
        if (s.argv[0] == "/usr/sbin/pw") EXPECT_TRUE(s.argv[1] == "-R" && s.argv[2] == kTarget) << l;
        if (s.argv[0] == "/usr/sbin/tzsetup") EXPECT_NE(l.find("-C " + std::string(kTarget)), std::string::npos) << l;
        if (s.argv[0] == "/usr/local/sbin/pkg") EXPECT_TRUE(s.argv[1] == "--rootdir" && s.argv[2] == kTarget) << l;
        if (s.argv[0] == "/bin/cp" || s.argv[0] == "/bin/mkdir") EXPECT_TRUE(s.argv.back().starts_with(kTarget)) << l;
    }
}

TEST(InstallPlan, InAnOrderThatWorks) {
    const auto p = plan(good());
    const std::vector<std::string> order{"gpart destroy", "gpart create", "-t efi", "-t freebsd-boot", "-t freebsd-swap",
        "-t freebsd-zfs", "bootcode", "newfs_msdos", "zpool create", "zfs create -o mountpoint=none zroot/ROOT ",
        "zroot/ROOT/default", "mount -t msdosfs", "install -U -y", "BOOTX64.EFI", "/etc/rc.conf", "usermod -n root -h -", "as-installed", "useradd", "zpool export"};
    int last = -1;
    for (const auto& o : order) { const int i = at(p, o); EXPECT_GT(i, last) << o; last = i; }
    // FreeBSD's accounts are on the disk before the desktop's package adds its own to them.
    EXPECT_LT(at(p, "install -U -y FreeBSD-set-base"), at(p, "install -U -y freebsd-x "));
    EXPECT_EQ(at(p, "zpool export"), int(p.size()) - 1);
    // The partitions' numbers are the ones used later.
    EXPECT_NE(line(p[at(p, "bootcode")]).find("-i 2 "), std::string::npos);
    EXPECT_NE(line(p[at(p, "zpool create")]).find("/dev/nda0p4"), std::string::npos);
    // A broken EFI partition doesn't stop the start. (Checked second: failok isn't looked at in the first pass.)
    EXPECT_NE(p[at(p, "/etc/fstab")].text.find("/dev/nda0p1\t/boot/efi\tmsdosfs\trw,failok\t2\t2\n"), std::string::npos);
    EXPECT_NE(p[at(p, "/etc/fstab")].text.find("/dev/nda0p3\tnone\tswap"), std::string::npos);
    // /tmp in memory, not a dataset emptied at each start: 8 GB, so the most, 2 GB.
    EXPECT_NE(p[at(p, "/etc/fstab")].text.find("tmpfs\t/tmp\ttmpfs\trw,mode=1777,nosuid,size=2048m\t0\t0\n"), std::string::npos);
    EXPECT_EQ(at(p, "zroot/tmp"), -1);
    EXPECT_GT(at(p, "chmod 1777 /tmp/fbx-target/tmp"), at(p, "mkdir -p /tmp/fbx-target/tmp"));
}

TEST(InstallPlan, TmpIsAQuarterOfTheMemoryBetweenHalfAndTwoGigabytes) {
    EXPECT_EQ(tmpSize(0), "512m");
    EXPECT_EQ(tmpSize(1 * kGiB), "512m");
    EXPECT_EQ(tmpSize(4 * kGiB), "1024m");
    EXPECT_EQ(tmpSize(6 * kGiB), "1536m");
    EXPECT_EQ(tmpSize(64 * kGiB), "2048m");
}

// What "Reset this computer" goes back to: whole, able to start, and with nobody in it.
TEST(InstallPlan, KeepsTheSystemAsInstalled) {
    Answers a = good();
    a.root_password = true;
    a.recovery_bytes = 2 * kGiB;
    for (const auto& p : {plan(good()), plan(a)}) {
        const int shot = at(p, "zfs snapshot zroot/ROOT/default@as-installed");
        ASSERT_GE(shot, 0);
        for (const char* before : {"install -U -y freebsd-x ", "BOOTX64.EFI", "/etc/fstab", "/boot/loader.conf", "/etc/rc.conf", "usermod -n root -h -"}) {
            EXPECT_GE(at(p, before), 0) << before;
            EXPECT_LT(at(p, before), shot) << before;
        }
        EXPECT_GT(at(p, "useradd"), shot);
        EXPECT_GT(at(p, "first-start"), shot);
        for (int i = 0; i < shot; ++i) EXPECT_EQ(p[i].input.find(good().password_hash), std::string::npos) << line(p[i]);
    }
}

TEST(InstallPlan, RoomForRecovery) {
    Answers a = good();
    a.recovery_bytes = 2 * kGiB;
    const auto p = plan(a);
    EXPECT_NE(line(p[at(p, "fbx-recovery")]).find("-s 2048m"), std::string::npos);
    // The loader takes the first partition, by number, with a system on it: never Recovery's.
    EXPECT_NE(line(p[at(p, "-t freebsd-ufs")]).find("add -i 5 "), std::string::npos);
    EXPECT_NE(line(p[at(p, "-t freebsd-zfs")]).find("add -i 4 "), std::string::npos);
    EXPECT_NE(line(p[at(p, "zpool create")]).find("/dev/nda0p4"), std::string::npos);
    EXPECT_NE(p[at(p, "/etc/fstab")].text.find("/dev/nda0p3\tnone\tswap"), std::string::npos);
    EXPECT_EQ(at(plan(good()), "fbx-recovery"), -1);
}

// Recovery is the stick's system without what is the stick's, marked only once it's whole;
// nobody can sign in there with a password that is known.
TEST(InstallPlan, RecoveryIsWholeBeforeItSaysSo) {
    Answers a = good();
    a.recovery_bytes = recoveryBytes(a.disk_bytes);
    a.keyboard = "us:dvorak"; a.locale = "ko_KR.UTF-8";
    const auto p = plan(a);
    // Its clock as the system's: a hardware clock on local time says nothing without the zone.
    EXPECT_GE(at(p, "tzsetup -s -C " + std::string(kTarget) + "/mnt " + a.timezone), 0);
    const int fs = at(p, "/sbin/newfs -U"), on = at(p, "mount -t ufs /dev/nda0p5 "), copy = at(p, "/bin/pax"), mark = at(p, "/mnt/etc/freebsdx-recovery");
    ASSERT_GE(fs, 0);
    EXPECT_LT(fs, on); EXPECT_LT(on, copy); EXPECT_LT(copy, mark);
    for (const char* w : {"/mnt/etc/fstab", "/mnt/etc/rc.conf", "/mnt/boot/loader.conf", "usermod -n live -h -", "chown -R live:live"}) {
        EXPECT_LT(copy, at(p, w)) << w; EXPECT_LT(at(p, w), mark) << w;
    }
    EXPECT_LT(mark, at(p, "/umount " + std::string(kTarget) + "/mnt "));
    EXPECT_LT(at(p, "pkg --rootdir"), copy);         // the system itself first
    EXPECT_NE(line(p[copy]).find("|^/etc/freebsdx-live$||"), std::string::npos);
    EXPECT_NE(line(p[copy]).find("|^/usr/local/share/freebsdx-live/.*||"), std::string::npos);
    EXPECT_NE(line(p[copy]).find("-X "), std::string::npos);     // (never into /dev, or itself)
    const auto config = p[at(p, ".config/freebsd-x/config")].text;
    EXPECT_NE(config.find("keymap.layout=us\nkeymap.variant=dvorak\n"), std::string::npos);
    EXPECT_EQ(p[at(p, "desktop/locale")].text, "ko_KR.UTF-8\n");
    for (const auto& s : p) if (s.path.find("/mnt/") != std::string::npos) { EXPECT_EQ(s.text.find("$6$"), std::string::npos); EXPECT_EQ(s.text.find("sam"), std::string::npos); }
    EXPECT_EQ(line(Step{.kind = Step::Kind::Run, .say = "", .argv = letGo()[0], .input = "", .path = "", .text = ""}), "/sbin/umount -f " + std::string(kTarget) + "/mnt ");
}
TEST(InstallPlan, NoRecoveryOnASmallDisk) {
    EXPECT_EQ(recoveryBytes(15'931'539'456), 0u);
    EXPECT_EQ(recoveryBytes(256 * kGiB), 3 * kGiB);
    for (const uint64_t d : {15'931'539'456ull, 20'000'000'000ull, 32'000'000'000ull}) EXPECT_TRUE(fits(d, recoveryBytes(d))) << d;
    EXPECT_EQ(at(plan(good()), "/mnt"), -1);
}

TEST(InstallPlan, SwapFitsTheComputer) {
    EXPECT_EQ(swapBytes(1 * kGiB, 256 * kGiB), 2 * kGiB);
    EXPECT_EQ(swapBytes(8 * kGiB - 300 * kMiB, 256 * kGiB), 8 * kGiB);
    EXPECT_EQ(swapBytes(64 * kGiB, 2000 * kGiB), 8 * kGiB);
    EXPECT_EQ(swapBytes(8 * kGiB, 32 * kGiB), 3 * kGiB);
    EXPECT_EQ(swapBytes(8 * kGiB, 15'931'539'456), 1 * kGiB);
}

TEST(InstallPlan, PasswordsOnlyOnInputAndRootNeverWithout) {
    for (const bool root : {false, true}) {
        Answers a = good();
        a.root_password = root;
        const auto p = plan(a);
        EXPECT_EQ(describe(p).find(kHash), std::string::npos);
        for (const auto& s : p) { EXPECT_EQ(line(s).find("$6$"), std::string::npos); EXPECT_EQ(s.text.find("$6$"), std::string::npos); }
        // Locked before anything else is done to accounts, then with the password if that was asked.
        const int locked = at(p, "usermod -n root"), r = root ? at(p, "usermod -n root", locked + 1) : locked;
        EXPECT_LT(locked, at(p, "useradd"));
        EXPECT_EQ(p[locked].argv.back(), "-");
        ASSERT_GE(r, 0);
        EXPECT_FALSE(p[r].may_fail);
        EXPECT_EQ(p[r].input, root ? kHash + "\n" : "");
        EXPECT_EQ(p[r].argv.back(), root ? "0" : "-");
    }
}

TEST(InstallPlan, OnlyHarmlessStepsMayFail) {
    int n = 0;
    for (const auto& s : plan(good())) n += s.may_fail;
    EXPECT_EQ(n, 4);                                 // no old partitions; nothing encrypted before (2); no firmware menu
}

TEST(InstallPlan, AnEncryptedDisk) {
    Answers a = good();
    a.recovery_bytes = 3 * kGiB;
    const auto plain = plan(a);
    EXPECT_EQ(at(plain, "geli init"), -1);
    EXPECT_GE(at(plain, "geli clear /dev/nda0p4"), 0);        // (an old one's mark: the loader would ask)
    EXPECT_LT(at(plain, "geli clear /dev/nda0p4"), at(plain, "zpool create"));
    EXPECT_EQ(plain[at(plain, "/etc/fstab")].text.find(".eli"), std::string::npos);
    EXPECT_EQ(plain[at(plain, "/boot/loader.conf")].text.find("geom_eli"), std::string::npos);

    a.disk_password = "correct horse";
    ASSERT_TRUE(problems(a, disks()).empty());
    const auto p = plan(a);
    const int clear = at(p, "geli clear /dev/nda0p4"), init = at(p, "geli init"), attach = at(p, "geli attach"), pool = at(p, "zpool create");
    ASSERT_TRUE(clear >= 0 && clear < init && init < attach && attach < pool);
    EXPECT_EQ(p[init].argv.back(), "/dev/nda0p4");
    EXPECT_NE(line(p[init]).find(" -b -g -d -B none "), std::string::npos);
    EXPECT_EQ(p[init].input, "correct horse\n");
    EXPECT_EQ(p[attach].input, "correct horse\n");
    EXPECT_FALSE(p[init].may_fail || p[attach].may_fail);
    EXPECT_EQ(p[pool].argv.back(), "/dev/nda0p4.eli");
    EXPECT_NE(p[at(p, "/etc/fstab")].text.find("/dev/nda0p3.eli\tnone\tswap"), std::string::npos);
    EXPECT_NE(p[at(p, "/boot/loader.conf")].text.find("geom_eli_load=\"YES\""), std::string::npos);
    EXPECT_EQ(line(p.back()), "/sbin/geli detach /dev/nda0p4.eli ");
    EXPECT_EQ(letGo(a).back().back(), "/dev/nda0p4.eli");
    EXPECT_EQ(letGo().back().front(), "/sbin/zpool");
    // Only ever on a command's input: not in the log, a file or a command line.
    EXPECT_EQ(describe(p).find("correct horse"), std::string::npos);
    for (const auto& s : p) { EXPECT_EQ(line(s).find("correct horse"), std::string::npos); EXPECT_EQ(s.text.find("correct horse"), std::string::npos); }
}

TEST(InstallPlan, ADiskPasswordThatCanBeTyped) {
    EXPECT_TRUE(goodDiskPassword("correct horse"));
    for (const std::string& bad : {std::string("short"), std::string(129, 'x'), std::string("비밀번호비밀번호"), std::string("tab\there!"), std::string("caf\xc3\xa9 au lait")}) {
        Answers a = good();
        a.disk_password = bad;
        EXPECT_FALSE(problems(a, disks()).empty()) << bad;
    }
}

} // namespace

// The computer's clock: local time where Windows was, as Windows left it; else UTC.
TEST(InstallPlan, TheClockAsWindowsLeftIt) {
    EXPECT_TRUE(windowsPartition("ms-reserved", false));
    EXPECT_TRUE(windowsPartition("ms-recovery", false));
    EXPECT_TRUE(windowsPartition("ntfs", true));
    for (const char* no : {"ntfs", "ms-basic-data", "efi", "freebsd-zfs", "fat32", "linux-data", ""})
        EXPECT_FALSE(windowsPartition(no, false)) << no;      // (a stick of files, another system)
    EXPECT_FALSE(windowsPartition("fat32", true));
    Answers a = good();
    EXPECT_EQ(at(plan(a), "/etc/wall_cmos_clock"), -1);
    a.clock_local = true;
    const auto p = plan(a);
    ASSERT_GE(at(p, "/etc/wall_cmos_clock"), 0);
    EXPECT_GT(at(p, "/etc/wall_cmos_clock"), at(p, "install -U -y FreeBSD-set-base"));
}

// What else the stick lists (Wi-Fi firmware): installed after the desktop, by plain names only.
TEST(InstallPlan, TheSticksOtherPackages) {
    Answers a = good();
    EXPECT_EQ(at(plan(a), "wifi-firmware"), -1);
    a.extras = {"wifi-firmware-iwlwifi-kmod", "wifi-firmware-rtw88-kmod"};
    EXPECT_TRUE(problems(a, disks()).empty());
    const auto p = plan(a);
    EXPECT_GT(at(p, "install -U -y wifi-firmware-iwlwifi-kmod wifi-firmware-rtw88-kmod"), at(p, "install -U -y freebsd-x "));
    for (const char* bad : {"", "-f", "a b", "x;y", "../x", "$(x)"}) {
        a.extras = {bad};
        EXPECT_FALSE(problems(a, disks()).empty()) << bad;
    }
}

// The installed system is neither the live stick nor Recovery: only the recovery partition is marked.
TEST(InstallPlan, TheInstalledSystemHasNoMark) {
    Answers a = good();
    for (const uint64_t recovery : {uint64_t{0}, 3 * kGiB}) {
        a.recovery_bytes = recovery;
        int marks = 0;
        for (const auto& s : plan(a)) {
            if (s.path.find("/etc/freebsdx-") == std::string::npos) continue;
            ++marks;
            EXPECT_EQ(s.path, "/tmp/fbx-target/mnt/etc/freebsdx-recovery");
        }
        EXPECT_EQ(marks, recovery ? 1 : 0);
    }
}

// The chip's own driver only where it is proven, and always the plain one behind it.
TEST(InstallPlan, TheGraphicsDriver) {
    const std::vector<std::string> plain{"xdrm", "xdrm_fb"}, intel{"xdrm", "xdrm_intel", "xdrm_fb"};
    EXPECT_EQ(driversFor(0x8086, 0x5917), intel);       // UHD 620
    EXPECT_EQ(driversFor(0x8086, 0x5912), intel);       // HD 630
    for (const auto& [v, d] : std::vector<std::pair<uint32_t, uint32_t>>{{0, 0}, {0x8086, 0x3ea0}, {0x8086, 0x9a49}, {0x1002, 0x5917}, {0x10de, 0x1c82}, {0x1234, 0x1111}})
        EXPECT_EQ(driversFor(v, d), plain) << v << ":" << d;
    Answers a = good();
    const auto file = [&](const std::string& end) {
        for (const auto& s : plan(a)) if (s.path.ends_with(end)) return s.text;
        return std::string();
    };
    EXPECT_EQ(file("/boot/loader.conf").find("xdrm_intel"), std::string::npos);
    a.drivers = driversFor(0x8086, 0x5917);
    EXPECT_TRUE(problems(a, disks()).empty());
    EXPECT_NE(file("/etc/rc.conf").find("kld_list=\"xdrm xdrm_intel xdrm_fb\""), std::string::npos);
    EXPECT_NE(file("/etc/rc.conf").find("freebsdx_wifi_enable=\"YES\""), std::string::npos);     // (or no Wi-Fi at all)
    EXPECT_NE(file("/boot/loader.conf").find("hw.xdrm_intel.gt=\"1\""), std::string::npos);
    EXPECT_NE(file("/boot/loader.conf").find("zfs_load"), std::string::npos);
}
