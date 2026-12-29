// Recovery's plan (recovery_plan.h): names that could reach another file system or be taken for an
// option are refused, /home and the old system are never touched, the computer starts from a
// reinstalled system only once all of it is there, and no password is in what is logged.
#include "xserver/home_copy.h"
#include "xserver/recovery_plan.h"
#include "xserver/system_mark.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx::xserver;
using namespace fbx::xserver::recovery;

namespace {
std::string line(const Step& s) { std::string o; for (const auto& w : s.argv) o += w + " "; return o; }
int at(const std::vector<Step>& p, const std::string& w, int from = 0) {
    for (size_t i = from; i < p.size(); ++i) if (line(p[i]).find(w) != std::string::npos) return int(i);
    return -1;
}
const std::string kHash = "$6$abcdefgh$" + std::string(86, 'x');
}

TEST(RecoveryPlan, OnlyBootEnvironmentsNames) {
    for (const char* ok : {"default", "freebsdx-1.0.0.202612251106", "15.1-RELEASE-p8_2026-12-01_101500", "a:b"}) EXPECT_TRUE(goodEnv(ok)) << ok;
    for (const char* no : {"", "../home", "a/b", "-r", ".", "a b", "a@snap", "a;b", "zroot/home"}) {
        EXPECT_FALSE(goodEnv(no)) << no;
        EXPECT_TRUE(goBack(no).empty()); EXPECT_TRUE(recovery::open(no, true).empty()); EXPECT_TRUE(reinstall(no, "/p").empty());
    }
    EXPECT_TRUE(reinstall("new", "").empty());
    EXPECT_TRUE(reinstall("new", "p").empty());
}

TEST(RecoveryPlan, Passwords) {
    const auto p = setPassword("sam", kHash);
    ASSERT_EQ(p.size(), 1u);
    EXPECT_EQ(p[0].input, kHash + "\n");
    EXPECT_EQ(install::describe(p).find("$6$"), std::string::npos);
    EXPECT_NE(line(p[0]).find("-R /tmp/fbx-system "), std::string::npos);        // the installed system's, not Recovery's
    for (const char* no : {"", "-n", "sam lee", "a:b"}) EXPECT_TRUE(setPassword(no, kHash).empty()) << no;
    EXPECT_TRUE(setPassword("sam", "secret").empty());
}

TEST(RecoveryPlan, ReinstallKeepsHomeAndTheOldSystem) {
    const auto p = reinstall("freebsdx-again", "/usr/local/share/freebsdx-live/repos");
    ASSERT_FALSE(p.empty());
    for (const auto& s : p) {
        const auto l = line(s);
        for (const char* never : {"zroot/home", "destroy", "gpart", "newfs", "zpool create", "rollback"}) EXPECT_EQ(l.find(never), std::string::npos) << l;
        if (l.starts_with("/bin/cp")) EXPECT_TRUE(s.argv[2].starts_with("/tmp/fbx-system/") && s.argv[3].starts_with("/tmp/fbx-new/")) << l;   // never back
        else EXPECT_EQ(l.find("/tmp/fbx-system"), std::string::npos) << l;
        EXPECT_EQ(s.argv[0][0], '/');
    }
    const int accounts = at(p, "fbx-system/etc/master.passwd"), pkgs = at(p, " install "), start = at(p, "activate");
    EXPECT_LT(accounts, pkgs);
    EXPECT_GT(at(p, "fbx-system/etc/master.passwd", pkgs), pkgs);
    EXPECT_EQ(start, int(p.size()) - 1);
    EXPECT_FALSE(p[pkgs].may_fail);
    EXPECT_FALSE(p[start].may_fail);
    // FreeBSD, then the desktop, then the Wi-Fi firmware, which alone may be missing.
    const int desktop = at(p, " install -U -y freebsd-x freebsd-x-kmod ");
    EXPECT_NE(line(p[pkgs]).find("FreeBSD-set-base"), std::string::npos);
    EXPECT_EQ(line(p[pkgs]).find("freebsd-x"), std::string::npos);
    EXPECT_GT(desktop, pkgs);
    EXPECT_FALSE(p[desktop].may_fail);
    int firmware = 0;
    for (size_t i = 0; i < p.size(); ++i)
        if (line(p[i]).find("wifi-firmware-") != std::string::npos) { ++firmware; EXPECT_GT(int(i), desktop); EXPECT_TRUE(p[i].may_fail); }
    EXPECT_EQ(firmware, 5);
    EXPECT_GT(at(p, "fbx-system/etc/master.passwd", desktop), desktop);
}

TEST(RecoveryPlan, ResetIsACopyOfTheSnapshot) {
    EXPECT_EQ(asInstalled("zroot/ROOT/default@2026-12-26\nzroot/ROOT/freebsdx-1.0.0.202612261945@as-installed\n"), "zroot/ROOT/freebsdx-1.0.0.202612261945@as-installed");
    for (const char* no : {"", "zroot/ROOT/default@as-installed-2\n", "zroot/home@as-installed\n", "zroot/ROOT/a/b@as-installed\n", "zroot/ROOT/@as-installed\n",
                           "other/ROOT/default@as-installed\n"}) { EXPECT_EQ(asInstalled(no), "") << no; EXPECT_TRUE(reset("new", no).empty()) << no; }
    EXPECT_TRUE(reset("-r", "zroot/ROOT/default@as-installed").empty());
    const auto p = reset("reset.202612262130", "zroot/ROOT/default@as-installed");
    ASSERT_FALSE(p.empty());
    for (const auto& s : p) {
        const auto l = line(s);
        for (const char* never : {"zroot/home", "destroy", "gpart", "newfs", "zpool", "rollback", "pkg"}) EXPECT_EQ(l.find(never), std::string::npos) << l;
        if (l.starts_with("/bin/cp")) EXPECT_TRUE(s.argv[2].starts_with("/tmp/fbx-system/") && s.argv[3].starts_with("/tmp/fbx-new/")) << l;
    }
    const int copy = at(p, "zfs clone"), who = at(p, "fbx-system/etc/master.passwd"), db = at(p, "pwd_mkdb"), start = at(p, "activate");
    EXPECT_LT(copy, who); EXPECT_LT(who, db); EXPECT_LT(db, start);
    EXPECT_EQ(start, int(p.size()) - 1);
    for (const int must : {copy, who, db, start}) EXPECT_FALSE(p[must].may_fail);
    const auto a = readAsk("what=reset\n");
    ASSERT_TRUE(a);
    EXPECT_FALSE(readAsk("what=reset\nenv=x"));
    EXPECT_TRUE(stepsFor(*a, "default", "new", "/p").empty());                              // (no snapshot)
    EXPECT_NE(at(undo(*a, "default", "reset.1"), "destroy zroot/ROOT/reset.1"), -1);
}

// A line in one of the system's files may be why it's reset: they were copied whole into the new one.
TEST(RecoveryPlan, ResetLeavesTheSystemsFilesAsInstalled) {
    const std::string rc = "hostname=\"old\"\nkld_list=\"broken\"\nhostname='desk.home'  # mine\nsshd_enable=\"YES\"\n"
                           "wlans_iwm0=\"wlan0\"\nifconfig_wlan0=\"WPA SYNCDHCP\"\n";
    const auto p = reset("reset.1", "zroot/ROOT/default@as-installed", rc);
    const int start = at(p, "activate");
    ASSERT_EQ(start, int(p.size()) - 1);
    for (const char* f : {"/etc/rc.conf", "/boot/loader.conf", "/etc/sysctl.conf", "/etc/fstab"}) {
        int copies = 0;
        for (const auto& s : p)
            if (s.argv[0] == "/bin/cp" && s.argv[2] == "/tmp/fbx-system" + std::string(f)) {
                ++copies;
                EXPECT_EQ("/tmp/fbx-new/var/backups/before-reset/", s.argv[3]);         // (only put aside)
                EXPECT_TRUE(s.may_fail);
            }
        EXPECT_EQ(1, copies) << f;
    }
    std::vector<std::string> set;
    for (const auto& s : p)
        if (s.argv[0] == "/usr/sbin/sysrc") {
            ASSERT_EQ(4u, s.argv.size());
            EXPECT_EQ("-f", s.argv[1]);
            EXPECT_EQ("/tmp/fbx-new/etc/rc.conf", s.argv[2]);
            set.push_back(s.argv[3]);
        }
    EXPECT_EQ((std::vector<std::string>{"hostname=desk.home", "wlans_iwm0=wlan0", "ifconfig_wlan0=WPA SYNCDHCP"}), set);
    // A reinstalled one keeps them, as its page says.
    const auto again = reinstall("new", "/p");
    EXPECT_NE(-1, at(again, "fbx-system/etc/rc.conf /tmp/fbx-new/etc/"));
    EXPECT_NE(-1, at(again, "fbx-system/etc/fstab /tmp/fbx-new/etc/"));
}

TEST(RecoveryPlan, OfAnRcConfOnlyPlainNamesAndNetworks) {
    for (const char* no : {"hostname=\"`reboot`\"", "hostname=\"$(id)\"", "hostname=\"a", "hostname=a; reboot", "hostname=\"a\"; reboot", "ifconfig_=\"x\"",
                           "ifconfig_a-b=\"x\"", "#hostname=\"a\"", "hostname=\"a\\\"b\"", "xsessiond_enable=\"NO\"", "hostname", "if hostname=x"})
        EXPECT_TRUE(nameAndNetworks(no).empty()) << no;
    EXPECT_EQ((std::vector<std::string>{"hostname="}), nameAndNetworks("hostname=\"\""));
    EXPECT_EQ((std::vector<std::string>{"hostname=a", "ifconfig_em0=inet 10.0.0.2/24", "defaultrouter=10.0.0.1"}),
              nameAndNetworks("  hostname=a # b\nifconfig_em0=\"inet 10.0.0.2/24\"\r\ndefaultrouter=10.0.0.1"));
}

TEST(RecoveryPlan, OpenAndClose) {
    EXPECT_NE(at(recovery::open("default", false), "-o ro"), -1);
    EXPECT_EQ(at(recovery::open("default", true), "-o ro"), -1);
    EXPECT_NE(at(recovery::open("default", false), "-N -R /tmp/fbx-system"), -1);            // (mounts nothing over Recovery)
    const auto c = close();
    for (const auto& s : c) EXPECT_TRUE(s.may_fail);
    EXPECT_NE(line(c.back()).find("export"), std::string::npos);
}

namespace {

TEST(Recovery, WhoMay) {
    const std::string pw = "# $FreeBSD$\nroot:" + kHash + ":0:0::0:0:Charlie &:/root:/bin/sh\nsam:" + kHash + ":1001:1001::0:0:Sam Lee,,:/home/sam:/bin/sh\n"
        "mina:" + kHash + ":1002:1002::0:0:Mina:/home/mina:/bin/sh\nout:*LOCKED*" + kHash + ":1003:1003::0:0::/home/out:/bin/sh\n"
        "svc:*:1004:1004::0:0::/:/usr/sbin/nologin\nnobody:*:65534:65534::0:0::/:/usr/sbin/nologin\nbroken:x:1005\n";
    const auto p = people(pw, "wheel:*:0:root,sam,out,svc\nvideo:*:44:mina\n");
    ASSERT_EQ(p.size(), 3u);
    EXPECT_EQ(p[0].full_name, "Sam Lee");
    EXPECT_TRUE(administrator(p, "sam"));
    for (const char* no : {"mina", "out", "root", "svc", "", "nobody"}) EXPECT_FALSE(administrator(p, no)) << no;
    EXPECT_FALSE(administrator(people(pw, ""), "sam"));
}
TEST(Recovery, WhatWasAsked) {
    ASSERT_TRUE(readAsk("what=goback\nenv=freebsdx-1.0.0.202612251106\n"));
    ASSERT_TRUE(readAsk("what=check\n"));
    ASSERT_TRUE(readAsk("what=reinstall"));
    const auto p = readAsk("what=password\nlogin=sam\npassword_hash=" + kHash + "\n");
    ASSERT_TRUE(p);
    for (const auto& s : stepsFor(*p, "default", "x", "/r"))
        for (const auto& w : s.argv) EXPECT_EQ(w.find(kHash), std::string::npos);
    for (const std::string no : {"", "env=default", "what=goback", "what=goback\nenv=-r", "what=goback\nenv=a/../b", "what=check\nenv=x", "what=burn", "what=reset\nquick=1",
                                 "what=check\nwhat=check", "what=password\nlogin=sam", "what=password\nlogin=-n\npassword_hash=x", "what=reinstall\npackages=/tmp"})
        EXPECT_FALSE(readAsk(no)) << no;
}
// After a failed one the computer starts what it did, before what was half made goes.
TEST(Recovery, Undoes) {
    const auto u = undo(*readAsk("what=reinstall"), "default", "reinstalled.1");
    size_t back = 99, gone = 99;
    for (size_t i = 0; i < u.size(); ++i) {
        EXPECT_TRUE(u[i].may_fail);
        if (u[i].argv.back() == "default") back = i;
        if (u[i].argv[1] == "destroy") { gone = i; EXPECT_EQ(u[i].argv.back(), "zroot/ROOT/reinstalled.1"); }
    }
    EXPECT_LT(back, gone);
    EXPECT_NE(gone, 99u);
    for (const auto& s : undo(*readAsk("what=reinstall"), "same", "same")) EXPECT_NE(s.argv[1], "destroy");
}
TEST(Recovery, HowFarACheckIs) {
    auto s = scrubbed("  scan: scrub in progress since Fri\n\t12.4G / 60G scanned, 6G / 60G issued\n\t0B repaired, 10.52% done, 00:01:00 to go\nerrors: No known data errors\n");
    EXPECT_FALSE(s.over); EXPECT_EQ(s.percent, 10);
    s = scrubbed("  scan: scrub in progress since Fri\n\t0B repaired, no estimated completion time\n");
    EXPECT_FALSE(s.over); EXPECT_EQ(s.percent, 0);
    s = scrubbed("  scan: scrub repaired 0B in 00:01:02 with 0 errors on Fri\nerrors: No known data errors\n");
    EXPECT_TRUE(s.over); EXPECT_FALSE(s.damage);
    s = scrubbed("  scan: scrub repaired 0B in 00:01:02 with 3 errors\nerrors: 3 data errors, use '-v' for a list\n");
    EXPECT_TRUE(s.over); EXPECT_TRUE(s.damage);
}
TEST(Recovery, Environments) {
    EXPECT_EQ(bootEnv("zroot/ROOT/default\n"), "default");
    for (const char* no : {"-", "", "other/ROOT/x", "zroot/ROOT", "zroot/ROOT/a/b"}) EXPECT_EQ(bootEnv(no), "") << no;
    EXPECT_EQ(envs("zroot/ROOT\nzroot/ROOT/b\nzroot/ROOT/default\n"), (std::vector<std::string>{"b", "default"}));
}
}  // namespace

TEST(RecoveryPlan, KeysAndRows) {
    const auto k = readKey("sam\ncorrect horse");
    ASSERT_TRUE(k);
    EXPECT_EQ(k->login, "sam"); EXPECT_EQ(k->password, "correct horse");
    for (const std::string no : {"", "sam", "sam\n", "\nx", "-n\nx", "a b\nx", "sam\nx\ny"}) EXPECT_FALSE(readKey(no)) << no;
    const auto r = readRows("admin\tsam\tSam Lee\nnow\tdefault\nodd\tx\n\nenv\t\nperson\tguest\t\nenv\tb");
    ASSERT_EQ(r.size(), 4u);
    EXPECT_EQ(r[0].full_name, "Sam Lee"); EXPECT_EQ(r[1].name, "default"); EXPECT_EQ(r[2].full_name, ""); EXPECT_EQ(r[3].name, "b");
}

TEST(RecoveryPlan, AnEncryptedDisk) {
    const auto s = openDisk("correct horse");
    EXPECT_EQ(line(s).find("correct"), std::string::npos);
    EXPECT_EQ(s.input, "correct horse\n");
    EXPECT_FALSE(s.may_fail);
    EXPECT_EQ(s.argv.back(), isEncrypted().back());
    const auto r = readRows("locked\tdisk\n");
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].kind, "locked");
}

TEST(RecoveryPlan, FilesToAStick) {
    const auto a = readAsk("what=copy\nlogin=sam\nto=da0s1\n");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->to, "da0s1");
    for (const char* no : {"what=copy\nlogin=sam\n", "what=copy\nto=da0s1\n", "what=copy\nlogin=../x\nto=da0s1\n", "what=copy\nlogin=sam\nto=../etc\n",
                           "what=copy\nlogin=sam\nto=da0s1\nenv=default\n", "what=check\nto=da0s1\n"})
        EXPECT_FALSE(readAsk(no)) << no;
    for (const auto& s : stepsFor(*a, "default", "new", "/p"))       // (the disk is only read)
        if (s.argv[0] == "/sbin/mount") EXPECT_NE(line(s).find("-o ro "), std::string::npos) << line(s);
    EXPECT_EQ(homeFolder("/home/sam"), "sam");
    EXPECT_EQ(homeFolder("/home/sam/"), "sam");
    for (const char* no : {"/", "/home", "/home/", "/home/..", "/home/a/b", "/root", "/home/.x", ""}) EXPECT_EQ(homeFolder(no), "") << no;
    EXPECT_EQ(line(close().front()), "/sbin/umount -f /tmp/fbx-system/home ");       // (before what it's on)
}

TEST(RecoveryPlan, APersonsOwnFileSystems) {
    const char* const listed = "zroot/home\nzroot/home/sam/photos\nzroot/home/sam\nzroot/home/samuel\nzroot/home/ann\nzroot/home/sam/a b\nzroot/homes/sam\n";
    EXPECT_EQ(homeSystems(listed, "sam"), (std::vector<std::string>{"sam", "sam/photos"}));
    EXPECT_EQ(homeSystems("zroot/home\n", "sam"), std::vector<std::string>{});
    EXPECT_EQ(homeSystems(listed, ""), std::vector<std::string>{});
    EXPECT_EQ(homeSystems("", "sam"), std::vector<std::string>{});
}

struct Folder {
    std::string at;
    Folder() { char d[] = "/tmp/fbxcopyXXXXXX"; at = ::mkdtemp(d); }
    ~Folder() { std::error_code e; std::filesystem::permissions(at + "/home/shut", std::filesystem::perms::owner_all, e); std::filesystem::remove_all(at, e); }
};
std::string in(const std::string& f) { std::ifstream i(f); return {std::istreambuf_iterator<char>(i), {}}; }

TEST(HomeCopy, WhatThereIsAndNothingElse) {
    namespace fs = std::filesystem;
    Folder t;
    const std::string h = t.at + "/home", s = t.at + "/stick";
    fs::create_directories(h + "/Pictures/2026");
    fs::create_directories(h + "/.cache/x");
    fs::create_directories(s);
    std::ofstream(h + "/letter.txt") << "hello";
    std::ofstream(h + "/empty");
    std::ofstream(h + "/Pictures/2026/sea.jpg") << std::string(3'000'000, 'x');
    std::ofstream(h + "/.cache/x/y") << "made again";
    std::ofstream(t.at + "/secret") << "not theirs";
    fs::create_symlink(t.at + "/secret", h + "/link");
    fs::create_directory_symlink(t.at, h + "/linked");
    ASSERT_EQ(::mkfifo((h + "/pipe").c_str(), 0600), 0);
    ASSERT_EQ(::chmod((h + "/letter.txt").c_str(), 04644), 0);
    const int from = ::open(h.c_str(), O_RDONLY | O_DIRECTORY), to = ::open(s.c_str(), O_RDONLY | O_DIRECTORY);
    HomeCopy c;
    int last = 0;
    c.percent = [&](int p) { EXPECT_GE(p, last); last = p; };
    const uint64_t all = c.room(from);
    EXPECT_GT(all, 3'000'000u);
    const auto r = c.copy(from, to, "Files of sam", all);
    EXPECT_EQ(r.end, Copied::End::Done);
    EXPECT_EQ(r.files, 3u);
    EXPECT_EQ(r.missed, 0u);
    EXPECT_GT(last, 80);
    const std::string n = s + "/Files of sam";
    EXPECT_EQ(in(n + "/letter.txt"), "hello");
    EXPECT_EQ(in(n + "/Pictures/2026/sea.jpg").size(), 3'000'000u);
    EXPECT_FALSE(fs::exists(n + "/.cache"));
    EXPECT_FALSE(fs::exists(n + "/pipe"));
    EXPECT_TRUE(fs::is_symlink(n + "/link") && fs::is_symlink(n + "/linked"));     // (never what they lead to)
    struct stat st{}, was{};
    ASSERT_EQ(::stat((n + "/letter.txt").c_str(), &st), 0);
    ASSERT_EQ(::stat((h + "/letter.txt").c_str(), &was), 0);
    EXPECT_EQ(static_cast<unsigned>(st.st_mode & 07777), 0644u);
    EXPECT_EQ(st.st_mtime, was.st_mtime);
    // Never into something that was there.
    EXPECT_EQ(c.copy(from, to, "Files of sam", all).end, Copied::End::Gone);
    fs::create_directory_symlink(t.at + "/elsewhere", s + "/trap");
    fs::create_directories(t.at + "/elsewhere");
    EXPECT_EQ(c.copy(from, to, "trap", all).end, Copied::End::Gone);
    EXPECT_TRUE(fs::is_empty(t.at + "/elsewhere"));
    ::close(from); ::close(to);
}

TEST(HomeCopy, StoppedAndWhatCantBeRead) {
    namespace fs = std::filesystem;
    if (::geteuid() == 0) GTEST_SKIP();
    Folder t;
    const std::string h = t.at + "/home", s = t.at + "/stick";
    fs::create_directories(h + "/shut");
    fs::create_directories(s);
    std::ofstream(h + "/a") << "a";
    std::ofstream(h + "/b") << "b";
    ASSERT_EQ(::chmod((h + "/a").c_str(), 0), 0);
    ASSERT_EQ(::chmod((h + "/shut").c_str(), 0), 0);
    const int from = ::open(h.c_str(), O_RDONLY | O_DIRECTORY), to = ::open(s.c_str(), O_RDONLY | O_DIRECTORY);
    HomeCopy c;
    std::string said;
    c.log = [&](const std::string& l) { said += l + "\n"; };
    const auto r = c.copy(from, to, "one", c.room(from));
    EXPECT_EQ(r.end, Copied::End::Done);
    EXPECT_EQ(r.missed, 2u);
    EXPECT_NE(said.find("not copied: a "), std::string::npos) << said;
    EXPECT_EQ(in(s + "/one/b"), "b");
    EXPECT_FALSE(fs::exists(s + "/one/a"));
    c.stopped = [] { return true; };
    EXPECT_EQ(c.copy(from, to, "two", 1).end, Copied::End::Stopped);
    ::close(from); ::close(to);
}

TEST(HomeCopy, NamesForFat) {
    EXPECT_EQ(fitName("What? 12:30.txt"), "What_ 12_30.txt");
    EXPECT_EQ(fitName("the end."), "the end_");
    EXPECT_EQ(fitName("\xec\x82\xac\xec\xa7\x84.jpg"), "\xec\x82\xac\xec\xa7\x84.jpg");
}

// "live" gets in without a password where a mark is: none may reach a system on the disk.
TEST(RecoveryPlan, NeverMarksTheSystemItMends) {
    const auto none = [](const std::vector<Step>& p) {
        ASSERT_FALSE(p.empty());
        for (const auto& s : p) {
            EXPECT_EQ((line(s) + s.path).find("/etc/freebsdx-"), std::string::npos) << line(s) << s.path;
            // (Nor all of this system's /etc, with its mark in it.)
            if (s.argv.size() > 2 && s.argv[0] == "/bin/cp") EXPECT_NE(s.argv[2], "/tmp/fbx-system/etc") << line(s);
        }
    };
    none(stepsFor({.what = Ask::What::GoBack, .env = "before", .login = {}, .hash = {}}, "default", "new", "/p"));
    none(stepsFor({.what = Ask::What::Reinstall, .env = {}, .login = {}, .hash = {}}, "default", "new", "/p"));
    none(stepsFor({.what = Ask::What::Check, .env = {}, .login = {}, .hash = {}}, "default", "new", "/p"));
    none(stepsFor({.what = Ask::What::Password, .env = {}, .login = "sam", .hash = kHash}, "default", "new", "/p"));
}

TEST(SystemMark, OnlyAPlainFileOfTheOwners) {
    char dir[] = "/tmp/fbxmarkXXXXXX";
    ASSERT_NE(::mkdtemp(dir), nullptr);
    const std::string f = std::string(dir) + "/mark", l = std::string(dir) + "/link";
    EXPECT_FALSE(systemMarked(f.c_str(), ::geteuid()));
    std::ofstream{f} << "";
    ASSERT_EQ(::chmod(f.c_str(), 0644), 0);
    EXPECT_TRUE(systemMarked(f.c_str(), ::geteuid()));
    EXPECT_FALSE(systemMarked(f.c_str(), ::geteuid() + 1));       // somebody else's
    ASSERT_EQ(::symlink(f.c_str(), l.c_str()), 0);
    EXPECT_FALSE(systemMarked(l.c_str(), ::geteuid()));
    for (const mode_t open : {0664, 0646}) {
        ASSERT_EQ(::chmod(f.c_str(), open), 0);
        EXPECT_FALSE(systemMarked(f.c_str(), ::geteuid())) << open;
    }
    EXPECT_FALSE(systemMarked(dir, ::geteuid()));
    ::unlink(l.c_str()); ::unlink(f.c_str()); ::rmdir(dir);
}

// A system as old as its installation looks for updates at once, not when the day has passed.
TEST(RecoveryPlan, ANewSystemLooksForUpdates) {
    const std::string snap = "zroot/ROOT/default@as-installed";
    for (const auto what : {Ask::What::Reset, Ask::What::Reinstall}) {
        Ask a;
        a.what = what;
        const auto p = stepsFor(a, "default", "new", "/packages", snap);
        ASSERT_GT(p.size(), 4u);
        EXPECT_EQ(p[p.size() - 4].argv[3], "activate");                      // (the new one starts, whatever comes of the rest)
        EXPECT_EQ(p[p.size() - 3].argv.back(), "/tmp/fbx-system/var/log");
        EXPECT_EQ(p[p.size() - 2].argv.back(), "/tmp/fbx-system/var/log/freebsdx-update.log");
        for (size_t i = p.size() - 3; i < p.size(); ++i) EXPECT_TRUE(p[i].may_fail);
    }
    Ask back;
    back.what = Ask::What::GoBack;
    back.env = "older";
    EXPECT_EQ(stepsFor(back, "default", "new", "").back().argv[3], "activate");
}
