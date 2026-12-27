// Recovery's "Remove everything" (recovery_erase.h): what's destroyed is all that's somebody's, and
// never the new system, its snapshot or another pool; nothing before the new system starts.
#include "xserver/recovery_erase.h"
#include <gtest/gtest.h>
#include <set>

using namespace fbx::xserver;
using namespace fbx::xserver::recovery;

namespace {
std::string line(const Step& s) { std::string o; for (const auto& w : s.argv) o += w + " "; return o; }
int at(const std::vector<Step>& p, const std::string& w) {
    for (size_t i = 0; i < p.size(); ++i) if (line(p[i]).find(w) != std::string::npos) return int(i);
    return -1;
}
const std::string kNew1 = "reset.202612262200";
const std::string kMade =                                   // as the installer makes it, and the new system
    "zroot\nzroot/ROOT\nzroot/ROOT/" + kNew1 + "\nzroot/ROOT/" + kNew1 + "@as-installed\nzroot/home\nzroot/tmp\nzroot/usr\nzroot/usr/ports\nzroot/usr/src\n"
    "zroot/var\nzroot/var/audit\nzroot/var/crash\nzroot/var/log\nzroot/var/mail\nzroot/var/tmp\n";
const std::string kSince =
    "zroot/ROOT/default\nzroot/ROOT/default@2026-12-26-20:00\nzroot/ROOT/freebsdx-1.0.0.202612261945\nzroot/ROOT/" + kNew1 + "@later\nzroot/home/ann\nzroot/home@monday\n"
    "zroot/home/ann@monday\nzroot/photos\nzroot/photos/2026\nzroot/vm-disk\nzroot/usr/local-stuff\nzroot/var/db-copy\nzroot/var/log@old\nzroot@all\nzroot/tmp/sam\n";
std::set<std::string> destroyed(const std::vector<Step>& p) {
    std::set<std::string> out;
    for (const auto& s : p) if (s.argv[0] == "/sbin/zfs" && s.argv[1] == "destroy") out.insert(s.argv.back());
    return out;
}
}

TEST(RecoveryErase, TheNewSystemKeepsNothingOfAnybody) {
    EXPECT_TRUE(blank("-r", "zroot/ROOT/default@as-installed").empty());
    EXPECT_TRUE(blank("new", "zroot/home@as-installed").empty());
    EXPECT_TRUE(blank("new", "").empty());
    const auto p = blank(kNew1, "zroot/ROOT/default@as-installed");
    ASSERT_FALSE(p.empty());
    for (const auto& s : p) {
        const auto l = line(s);
        for (const char* never : {"destroy", "passwd", "/etc/ssh", "wpa_supplicant", "/home", "initialize"}) EXPECT_EQ(l.find(never), std::string::npos) << l;
        if (s.kind == Step::Kind::Write) EXPECT_EQ(s.path, "/tmp/fbx-new/usr/local/etc/freebsdx/new-computer");
    }
    EXPECT_EQ(at(p, "activate"), int(p.size()) - 1);        // all of it there first
    EXPECT_FALSE(p.back().may_fail);
}

TEST(RecoveryErase, WhatGoes) {
    const auto p = eraseRest(kMade + kSince, kNew1);
    EXPECT_EQ(destroyed(p), (std::set<std::string>{"zroot/ROOT/default", "zroot/ROOT/freebsdx-1.0.0.202612261945", "zroot/ROOT/" + kNew1 + "@later", "zroot/home",
                             "zroot/photos", "zroot/vm-disk", "zroot/usr/local-stuff", "zroot/var/db-copy", "zroot/var/log@old", "zroot@all", "zroot/tmp/sam"}));
    EXPECT_LT(at(p, "destroy -R -f zroot/home "), at(p, "zfs create -o mountpoint=/home zroot/home "));
    for (const char* emptied : {"/tmp ", "/usr/ports ", "/usr/src ", "/var/audit ", "/var/crash ", "/var/log ", "/var/mail ", "/var/tmp "}) {
        const int m = at(p, "mount -t zfs zroot" + std::string(emptied));
        ASSERT_NE(m, -1) << emptied;
        EXPECT_FALSE(p[m].may_fail) << emptied;             // (find in what isn't mounted would empty nothing, and say it did)
    }
    for (const auto& s : p) if (s.argv[0] == "/usr/bin/find") { EXPECT_EQ(s.argv[1], "-x"); EXPECT_EQ(s.argv[2], "/tmp/fbx-system"); EXPECT_FALSE(s.may_fail); }
    EXPECT_TRUE(destroyed(eraseRest(kMade + "zroot/my photos\n", kNew1)).contains("zroot/my photos"));      // (a name ZFS takes)
    // A computer nobody did anything on: only /home.
    EXPECT_EQ(destroyed(eraseRest(kMade, kNew1)), (std::set<std::string>{"zroot/home"}));
}

TEST(RecoveryErase, NothingUnlessTheNewSystemStandsAlone) {
    const std::string snap = "zroot/ROOT/" + kNew1 + "@as-installed\n";
    std::string without = kMade; without.erase(without.find(snap), snap.size());
    EXPECT_TRUE(eraseRest(without + "zroot/ROOT/default\nzroot/ROOT/default@as-installed\n", kNew1).empty());   // (still made from the old one)
    EXPECT_TRUE(eraseRest(kMade, "other").empty());
    EXPECT_TRUE(eraseRest(kMade, "").empty());
    EXPECT_TRUE(eraseRest("", kNew1).empty());
    for (const char* odd : {"tank/data", "zroot2", "zroot2/x", "-r", "zroot/", "zroot//x", "zroot/x@", "zroot/x@a@b", "zroot/x@a%b", "zroot/x@a,b", "zroot/x#mark"})
        EXPECT_TRUE(eraseRest(kMade + odd + "\n", kNew1).empty()) << odd;
}

TEST(RecoveryErase, Looked) {
    EXPECT_TRUE(erased(kMade, kNew1));
    EXPECT_FALSE(erased("", kNew1));
    EXPECT_FALSE(erased(kMade, "other"));
    for (const char* left : {"zroot/ROOT/default\n", "zroot/home/ann\n", "zroot/home@monday\n", "zroot/photos\n", "zroot/a b\n"}) EXPECT_FALSE(erased(kMade + left, kNew1)) << left;
}

TEST(RecoveryErase, Asked) {
    const auto a = readAsk("what=erase\n"), q = readAsk("what=erase\nquick=1\n");
    ASSERT_TRUE(a && q);
    EXPECT_FALSE(a->quick); EXPECT_TRUE(q->quick);
    for (const char* no : {"what=reset\nquick=1", "what=erase\nquick=0", "what=erase\nenv=x", "what=erase\nlogin=sam"}) EXPECT_FALSE(readAsk(no)) << no;
    EXPECT_TRUE(stepsFor(*a, "default", "new", "/p", "zroot/ROOT/default@as-installed").empty());      // (never by that way)
    EXPECT_NE(at(undo(*a, "default", "reset.1"), "destroy zroot/ROOT/reset.1"), -1);
    EXPECT_TRUE(canErase(kMade + kSince)); EXPECT_FALSE(canErase("")); EXPECT_FALSE(canErase(kMade + "tank\n"));
    for (const auto& s : forget(false, true)) EXPECT_TRUE(s.may_fail);
    EXPECT_EQ(at(forget(true, true), "/bin/dd"), -1);
    EXPECT_EQ(at(forget(true, false), "/var/log"), -1);
}

// The block each file system's log keeps is let go of, or the overwriting passes it by.
TEST(RecoveryErase, NoLogKeepsWhatItHeld) {
    const auto p = dropLogs(kMade, kNew1);
    ASSERT_FALSE(p.empty());
    // (Neither stays: the new system waits for the disk as any other.)
    EXPECT_EQ(line(p[0]), "/sbin/zfs set sync=disabled zroot ");
    EXPECT_EQ(line(p[1]), "/sbin/sysctl vfs.zfs.zil.replay_disable=1 ");
    EXPECT_EQ(line(p[p.size() - 2]), "/sbin/sysctl vfs.zfs.zil.replay_disable=0 ");
    EXPECT_EQ(line(p.back()), "/sbin/zfs inherit sync zroot ");
    for (const char* s : {"/ROOT/reset.202612262200 ", "/tmp ", "/usr/ports ", "/usr/src ", "/var/audit ", "/var/crash ", "/var/log ", "/var/mail ", "/var/tmp "}) {
        const int m = at(p, "/sbin/mount -t zfs zroot" + std::string(s));
        ASSERT_NE(m, -1) << s;
        EXPECT_EQ(line(p[size_t(m) + 1]), "/sbin/umount /tmp/fbx-system ") << s;
    }
    for (const auto& s : p) EXPECT_FALSE(s.may_fail) << line(s);
    EXPECT_EQ(at(dropLogs("zroot\nzroot/ROOT\nzroot/ROOT/" + kNew1 + "\n", kNew1), "zroot/var/log"), -1);     // (not there: not opened)
    EXPECT_TRUE(dropLogs("zroot\n", kNew1).empty());
}

TEST(RecoveryErase, Overwriting) {
    const auto p = overwrite();
    EXPECT_LT(at(p, "wait -t free"), at(p, "initialize zroot"));
    EXPECT_LT(at(p, "zpool sync"), at(p, "initialize -u zroot"));
    EXPECT_EQ(line(shutPool()[0]), "/sbin/zpool export zroot ");
    EXPECT_EQ(line(openPool()[0]), "/sbin/zpool import -f -N -R /tmp/fbx-system zroot ");      // (nothing of it mounted)
    EXPECT_EQ(line(openPool()[1]), "/sbin/zpool scrub -w zroot ");
    for (const auto& s : p) EXPECT_EQ(s.may_fail, line(s).find("initialize -u") != std::string::npos) << line(s);
    EXPECT_FALSE(p.back().may_fail);
    auto o = overwritten("  nda0p4  ONLINE  0 0 0  (12% initialized, started at Sat Dec 26 22:00:01 2026)\n");
    EXPECT_TRUE(o.going); EXPECT_FALSE(o.over); EXPECT_EQ(o.percent, 12);
    o = overwritten("  nda0p4  ONLINE  0 0 0  (100% initialized, completed at Sat Dec 26 22:10:01 2026)\n");
    EXPECT_TRUE(o.over); EXPECT_EQ(o.percent, 100);
    o = overwritten("  nda0p4  ONLINE  0 0 0  (40% initialized, suspended, started at Sat Dec 26)\n");
    EXPECT_FALSE(o.over); EXPECT_FALSE(o.going);
    EXPECT_FALSE(overwritten("  nda0p4  ONLINE  0 0 0  (uninitialized)\n").over);
}

TEST(RecoveryErase, UpdatesAreLookedForAgain) {
    const auto p = eraseRest(kMade, kNew1);
    const int gone = at(p, "-name freebsdx-update.log -delete");
    EXPECT_LT(at(p, "mount -t zfs zroot/var/log "), gone);
    EXPECT_LT(gone, at(p, "/usr/bin/truncate"));                              // (emptied instead, it would be new)
}
