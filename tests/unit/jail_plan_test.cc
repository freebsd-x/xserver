// The jailed shell's plan (jail_plan.h): who is given one, that nothing of the computer's
// can be changed or of anybody else's seen in it, and that no secret goes into its /etc.

#include "xserver/jail_plan.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::jailshell;

namespace {

const std::vector<std::string> kShells{"/bin/sh", "/bin/csh", "/usr/local/bin/zsh", "/home/kim/sh", "/tmp/sh"};

Account kim() { return {.login = "kim", .uid = 1002, .gid = 1002, .group = "kim", .full_name = "Kim Min", .home = "/home/kim", .shell = "/bin/sh"}; }

bool has(const std::vector<std::string>& in, std::string_view what) { return std::find(in.begin(), in.end(), what) != in.end(); }

TEST(JailPlan, OnlyAnOrdinaryPersonHasOne) {
    EXPECT_EQ(Refusal::None, mayHave(kim(), false, kShells));
    EXPECT_EQ(Refusal::Administrator, mayHave(kim(), true, kShells));
    for (const uint32_t uid : {0u, 1u, 999u, 65534u, 4000000000u}) {
        Account a = kim();
        a.uid = uid;
        EXPECT_EQ(Refusal::NotAPerson, mayHave(a, false, kShells)) << uid;
    }
    // A group of the system's as its own would come into the jail with it.
    for (const uint32_t gid : {0u, 5u, 44u, 999u, 65534u}) {
        Account a = kim();
        a.gid = gid;
        EXPECT_EQ(Refusal::Group, mayHave(a, false, kShells)) << gid;
    }
    for (const char* name : {"", "a:b", "a\nb", "-x", "a b", "a/b"}) {
        Account a = kim();
        a.login = name;
        EXPECT_EQ(Refusal::Name, mayHave(a, false, kShells)) << name;
        a = kim();
        a.group = name;
        EXPECT_EQ(Refusal::Name, mayHave(a, false, kShells)) << name;
    }
}

TEST(JailPlan, ItsHomeIsOneFolderInHome) {
    for (const char* home : {"", "/", "/home", "/home/", "/home/kim/", "/home/kim/x", "/home/../etc", "/home/.", "/home/..", "/home//kim",
                             "/usr/home/kim", "/etc", "/root", "/var/kim", "home/kim", "/home/ki m", "/home/kim\n", "/home/k:m", "/tmp/kim"}) {
        Account a = kim();
        a.home = home;
        EXPECT_EQ(Refusal::Home, mayHave(a, false, kShells)) << home;
    }
    Account a = kim();
    a.home = "/home/kim.min-2";
    EXPECT_EQ(Refusal::None, mayHave(a, false, kShells));
}

TEST(JailPlan, ItsShellIsOneOfTheComputers) {
    for (const char* shell : {"", "sh", "/bin/bash", "/usr/sbin/nologin", "/bin/../bin/sh", "/home/kim/sh", "/tmp/sh", "/bin/sh -c x"}) {
        Account a = kim();
        a.shell = shell;
        EXPECT_EQ(Refusal::Shell, mayHave(a, false, kShells)) << shell;
    }
    Account a = kim();
    a.shell = "/usr/local/bin/zsh";
    EXPECT_EQ(Refusal::None, mayHave(a, false, kShells));
}

TEST(JailPlan, OnlyItsHomeAndTmpCanBeChanged) {
    const auto all = mounts(kim());
    const std::string root = rootOf(1002);
    EXPECT_EQ("/var/run/xsessiond/jails/1002", root);
    ASSERT_FALSE(all.empty());
    EXPECT_EQ(root, all[0].to);                                  // the root itself first
    EXPECT_EQ(Mount::Kind::Memory, all[0].kind);
    std::vector<std::string> writable;
    for (const auto& m : all) {
        EXPECT_TRUE(m.to == root || m.to.starts_with(root + "/")) << m.to;
        EXPECT_EQ(std::string::npos, m.to.find("..")) << m.to;
        if (m.kind == Mount::Kind::Folder && m.read_only) {
            EXPECT_TRUE(m.from == "/bin" || m.from == "/sbin" || m.from == "/lib" || m.from == "/libexec" || m.from == "/usr") << m.from;
            EXPECT_EQ(root + m.from, m.to);
        }
        if (m.kind == Mount::Kind::Memory) EXPECT_GT(m.bytes, 0u);
        if (!m.read_only && m.kind != Mount::Kind::Devices && m.to != root) writable.push_back(m.to);
    }
    EXPECT_EQ((std::vector<std::string>{root + "/tmp", root + "/home/kim"}), writable);
    // Nothing runs from /tmp; the home folder is the account's own, from where it is.
    for (const auto& m : all) {
        if (m.to == root + "/tmp") EXPECT_FALSE(m.runs);
        if (m.to == root + "/home/kim") EXPECT_EQ("/home/kim", m.from);
        // Nothing of /etc, /var, /root, /boot or another's home is mounted.
        for (const char* never : {"/etc", "/var", "/root", "/boot", "/home", "/media", "/"}) EXPECT_NE(never, m.from);
    }
    // Every mount point is made first, each under the one before it.
    const auto made = folders(kim());
    for (const auto& m : all)
        if (m.to != root) EXPECT_NE(made.end(), std::find(made.begin(), made.end(), m.to.substr(root.size()))) << m.to;
}

TEST(JailPlan, NoSecretAndNobodyElseInItsEtc) {
    Account a = kim();
    a.full_name = "Kim:0:0,\nroot::0:0";                         // (nothing of it ends a field or a line)
    const std::string pw = masterPasswd(a);
    EXPECT_EQ(2, std::count(pw.begin(), pw.end(), '\n'));
    EXPECT_NE(std::string::npos, pw.find("root:*:0:0:"));
    EXPECT_NE(std::string::npos, pw.find("kim:*:1002:1002::0:0:Kim00root00:/home/kim:/bin/sh\n"));
    EXPECT_EQ(std::string::npos, pw.find('$'));                  // no hash
    EXPECT_EQ("wheel:*:0:root\nkim:*:1002:\n", group(kim()));
    for (const bool network : {false, true})
        for (const auto& f : copied(network)) {
            for (const char* never : {"master.passwd", "spwd", "rc.conf", "wpa_supplicant", "ssh", "pwd.db", "passwd", "group", "fstab", "sudoers", "doas"})
                EXPECT_EQ(std::string::npos, f.find(never)) << f;
            EXPECT_TRUE(f.starts_with("/etc/") || f.starts_with("/var/run/ld-elf")) << f;
        }
    EXPECT_FALSE(has(copied(false), "/etc/resolv.conf"));
    EXPECT_TRUE(has(copied(true), "/etc/resolv.conf"));
}

TEST(JailPlan, TheJailAllowsNothing) {
    const auto value = [](const std::vector<Setting>& s, std::string_view name) {
        const auto it = std::ranges::find(s, name, &Setting::name);
        return it == s.end() ? std::string("(none)") : it->value;
    };
    const auto off = settings(kim(), false, "imac");
    EXPECT_EQ("fbx-shell-1002", value(off, "name"));
    EXPECT_EQ(rootOf(1002), value(off, "path"));
    EXPECT_EQ("disable", value(off, "ip4"));
    EXPECT_EQ("disable", value(off, "ip6"));
    EXPECT_EQ("3", value(off, "securelevel"));
    EXPECT_EQ("0", value(off, "children.max"));
    EXPECT_EQ("2", value(off, "enforce_statfs"));
    for (const auto& s : off)
        if (s.name.starts_with("allow.")) EXPECT_EQ("false", s.value) << s.name;
    for (const char* must : {"allow.mount", "allow.raw_sockets", "allow.chflags", "allow.suser", "allow.sysvipc", "allow.unprivileged_proc_debug"})
        EXPECT_EQ("false", value(off, must)) << must;
    const auto on = settings(kim(), true, "imac");
    EXPECT_EQ("inherit", value(on, "ip4"));
    EXPECT_EQ("inherit", value(on, "ip6"));
    for (const auto& s : on)
        if (s.name.starts_with("allow.")) EXPECT_EQ("false", s.value) << s.name;
}

TEST(JailPlan, NothingOfTheDesktopInItsEnvironment) {
    const auto env = environment(kim());
    for (const auto& e : env)
        for (const char* never : {"XBUS", "XSESSIOND", "WAYLAND", "XDG_RUNTIME", "BROWSER", "SSH_", "LD_"}) EXPECT_EQ(std::string::npos, e.find(never)) << e;
    EXPECT_TRUE(has(env, "HOME=/home/kim"));
    EXPECT_TRUE(has(env, "USER=kim"));
    EXPECT_TRUE(has(env, "SHELL=/bin/sh"));
}

TEST(JailPlan, WhoItIsIsCheckedBeforeTheShell) {
    const Account a = kim();
    EXPECT_TRUE(asItShouldBe(a, 1002, 1002, 1002, 1002, 1002, 1002, {1002}));
    EXPECT_TRUE(asItShouldBe(a, 1002, 1002, 1002, 1002, 1002, 1002, {}));
    for (int which = 0; which < 6; ++which) {                    // any one of the six still root's
        uint32_t ids[6] = {1002, 1002, 1002, 1002, 1002, 1002};
        ids[which] = 0;
        EXPECT_FALSE(asItShouldBe(a, ids[0], ids[1], ids[2], ids[3], ids[4], ids[5], {1002})) << which;
    }
    for (const uint32_t g : {0u, 5u, 44u, 1003u}) EXPECT_FALSE(asItShouldBe(a, 1002, 1002, 1002, 1002, 1002, 1002, {1002, g})) << g;
}

TEST(JailPlan, FewDevicesAndNoNetworkUnlessAllowed) {
    for (const auto& d : devices())
        for (const char* never : {"da", "ada", "nda", "mem", "kmem", "drm", "input", "bpf", "dsp", "ttyv", "console", "io", "mixer", "video", "uhid"})
            EXPECT_FALSE(d.starts_with(never)) << d;
    EXPECT_TRUE(has(devices(), "null"));
    EXPECT_TRUE(has(devices(), "pts/*"));
    EXPECT_FALSE(networkAllowed("", "kim"));
    EXPECT_FALSE(networkAllowed("kimmy\nlee\n", "kim"));
    EXPECT_FALSE(networkAllowed("kim\n", ""));
    EXPECT_TRUE(networkAllowed("lee\nkim\n", "kim"));
    EXPECT_TRUE(networkAllowed("kim", "kim"));
    EXPECT_FALSE(tooMany({}, 100));
    EXPECT_FALSE(tooMany({1, 2, 3, 80, 85, 91, 92, 93, 94, 95, 96}, 100));
    EXPECT_TRUE(tooMany({91, 92, 93, 94, 95, 96, 97, 98}, 100));
}

TEST(JailPlan, OnlyItsOwnLeftoversAreCleaned) {
    EXPECT_EQ(1002, uidOfRoot("1002"));
    EXPECT_EQ(65533, uidOfRoot("65533"));
    for (const char* name : {"", ".", "..", "0", "999", "65534", "01002", "1002x", "-1002", "1002/..", "100200"}) EXPECT_EQ(-1, uidOfRoot(name)) << name;
}

}  // namespace
