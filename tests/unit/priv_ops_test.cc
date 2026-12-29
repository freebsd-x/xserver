// The privilege broker's allowlist + argument validator — the security boundary.
// These cases ARE the security property: only known verbs with safe args pass.

#include "xserver/priv_ops.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::privops;

TEST(PrivOps, KnownVerbs) {
    EXPECT_TRUE(knownVerb(kResolvConfWrite));
    EXPECT_FALSE(knownVerb("resolvconf.read"));
    EXPECT_FALSE(knownVerb("exec"));
    EXPECT_FALSE(knownVerb(""));
}

TEST(PrivOps, UnknownVerbAlwaysRejected) {
    EXPECT_FALSE(validateOp("reboot", ""));
    EXPECT_FALSE(validateOp("rm", "-rf /"));
    EXPECT_FALSE(validateOp("", "anything"));
}

// ── resolvconf.write ──────────────────────────────────────────────────────────

TEST(PrivOps, ResolvConfAcceptsNameserverLines) {
    EXPECT_TRUE(validateOp(kResolvConfWrite, "nameserver 1.1.1.1\n"));
    EXPECT_TRUE(validateOp(kResolvConfWrite,
                           "# written by com.freebsdx.DnsConfig\n"
                           "nameserver 1.1.1.1\nnameserver 8.8.8.8\n"));
    EXPECT_TRUE(validateOp(kResolvConfWrite, "nameserver 2606:4700:4700::1111\n"));
}

TEST(PrivOps, ResolvConfRejectsNonNameserverDirectives) {
    // Only comments + nameserver lines allowed — no options/search/etc.
    EXPECT_FALSE(validateOp(kResolvConfWrite, "options rotate\n"));
    EXPECT_FALSE(validateOp(kResolvConfWrite, "search evil.example\n"));
    EXPECT_FALSE(validateOp(kResolvConfWrite, "nameserver 1.1.1.1\noptions ndots:5\n"));
}

TEST(PrivOps, ResolvConfRejectsInjectionAndJunk) {
    EXPECT_FALSE(validateOp(kResolvConfWrite, "nameserver 1.1.1.1; rm -rf /\n"));  // space+junk
    EXPECT_FALSE(validateOp(kResolvConfWrite, "nameserver \n"));                    // empty field
    EXPECT_FALSE(validateOp(kResolvConfWrite, ""));                                 // empty body
    EXPECT_FALSE(validateOp(kResolvConfWrite, std::string(5000, 'x')));             // oversized
}

// ── firewall.enable ──────────────────────────────────────────────────────────

TEST(PrivOps, FirewallEnableAcceptsOnlyZeroOrOne) {
    EXPECT_TRUE(knownVerb(kFirewallEnable));
    EXPECT_TRUE(validateOp(kFirewallEnable, "0"));
    EXPECT_TRUE(validateOp(kFirewallEnable, "1"));
}

TEST(PrivOps, FirewallEnableRejectsAnythingElse) {
    EXPECT_FALSE(validateOp(kFirewallEnable, ""));
    EXPECT_FALSE(validateOp(kFirewallEnable, "2"));
    EXPECT_FALSE(validateOp(kFirewallEnable, "-e"));         // can't smuggle a flag
    EXPECT_FALSE(validateOp(kFirewallEnable, "1 -f /etc/evil"));
    EXPECT_FALSE(validateOp(kFirewallEnable, "true"));
}

// ── kmod.unload ──────────────────────────────────────────────────────────────

TEST(PrivOps, KmodUnloadAcceptsModuleNames) {
    EXPECT_TRUE(knownVerb(kKmodUnload));
    EXPECT_TRUE(validateOp(kKmodUnload, "ichsmb.ko"));
    EXPECT_TRUE(validateOp(kKmodUnload, "if_em"));
    EXPECT_TRUE(validateOp(kKmodUnload, "cpufreq"));
}

TEST(PrivOps, KmodUnloadRejectsFlagsAndInjection) {
    EXPECT_FALSE(validateOp(kKmodUnload, ""));
    EXPECT_FALSE(validateOp(kKmodUnload, "-f"));             // can't start with a flag
    EXPECT_FALSE(validateOp(kKmodUnload, "a b"));            // space
    EXPECT_FALSE(validateOp(kKmodUnload, "mod;reboot"));     // shell-ish
    EXPECT_FALSE(validateOp(kKmodUnload, "../../boot/kernel")); // slash
    EXPECT_FALSE(validateOp(kKmodUnload, std::string(65, 'a'))); // too long
}

// ── service.start / service.stop ─────────────────────────────────────────────

TEST(PrivOps, ServiceControlAcceptsRcNames) {
    EXPECT_TRUE(knownVerb(kServiceStart));
    EXPECT_TRUE(knownVerb(kServiceStop));
    EXPECT_TRUE(validateOp(kServiceStart, "sshd"));
    EXPECT_TRUE(validateOp(kServiceStop, "ntpd"));
    EXPECT_TRUE(validateOp(kServiceStop, "hostid_save"));
}

TEST(PrivOps, ServiceControlRejectsSessionCriticalAndInjection) {
    // Stopping these from a panel would kill the desktop session itself.
    EXPECT_FALSE(validateOp(kServiceStop, "xsessiond"));
    EXPECT_FALSE(validateOp(kServiceStop, "seatd"));
    EXPECT_FALSE(validateOp(kServiceStart, "xsessiond"));
    EXPECT_FALSE(validateOp(kServiceStop, ""));
    EXPECT_FALSE(validateOp(kServiceStop, "-j"));             // flag
    EXPECT_FALSE(validateOp(kServiceStop, "sshd onerestart")); // extra argv
    EXPECT_FALSE(validateOp(kServiceStop, "../../bin/sh"));
    EXPECT_FALSE(validateOp(kServiceStop, "sshd.old"));       // no '.' in rc names
    EXPECT_FALSE(validateOp(kServiceStop, std::string(33, 'a')));
}

// ── zfs.scrub / be.activate / be.destroy ─────────────────────────────────────

TEST(PrivOps, ZfsAndBeAcceptRealNames) {
    EXPECT_TRUE(validateOp(kZfsScrub, "zroot"));
    EXPECT_TRUE(validateOp(kBeActivate, "15.1-RELEASE-p3_2026-10-26_213713"));
    EXPECT_TRUE(validateOp(kBeDestroy, "default"));
}

TEST(PrivOps, ZfsAndBeRejectDatasetPathsAndFlags) {
    EXPECT_FALSE(validateOp(kBeDestroy, "zroot/ROOT/default"));  // no dataset paths
    EXPECT_FALSE(validateOp(kBeDestroy, "-F"));
    EXPECT_FALSE(validateOp(kBeDestroy, "default@snap"));
    EXPECT_FALSE(validateOp(kZfsScrub, "-s"));                 // would stop a scrub
    EXPECT_FALSE(validateOp(kZfsScrub, "zroot tank"));
    EXPECT_FALSE(validateOp(kBeActivate, ""));
}

// ── jail.remove ──────────────────────────────────────────────────────────────

TEST(PrivOps, JailRemoveOnlyPositiveJids) {
    EXPECT_TRUE(validateOp(kJailRemove, "3"));
    EXPECT_TRUE(validateOp(kJailRemove, "123456789"));
    EXPECT_FALSE(validateOp(kJailRemove, "0"));
    EXPECT_FALSE(validateOp(kJailRemove, "07"));
    EXPECT_FALSE(validateOp(kJailRemove, "-a"));               // jail -r -a would remove all
    EXPECT_FALSE(validateOp(kJailRemove, "web"));
    EXPECT_FALSE(validateOp(kJailRemove, "1234567890"));
}

TEST(PrivOps, FirewallStateOnlyAsks) {
    EXPECT_TRUE(knownVerb(kFirewallState));
    EXPECT_TRUE(validateOp(kFirewallState, "1"));
    for (const char* bad : {"", "0", "-e", "1 -d"}) EXPECT_FALSE(validateOp(kFirewallState, bad)) << bad;
    EXPECT_TRUE(needsAdministrator(kFirewallState).empty());    // anyone may know
}

TEST(PrivOps, FirewallBlockInIsAOneWayTrigger) {
    EXPECT_TRUE(knownVerb(kFirewallBlockIn));
    EXPECT_TRUE(validateOp(kFirewallBlockIn, "1"));
    EXPECT_FALSE(validateOp(kFirewallBlockIn, "0"));            // undo is firewall.enable
    EXPECT_FALSE(validateOp(kFirewallBlockIn, ""));
    EXPECT_FALSE(validateOp(kFirewallBlockIn, "pass in all"));  // never a client ruleset
}

TEST(PrivOps, WlanStateOnlyWifiInterfaces) {
    EXPECT_TRUE(knownVerb(kWlanState));
    EXPECT_TRUE(validateOp(kWlanState, "wlan0:0"));
    EXPECT_TRUE(validateOp(kWlanState, "wlan12:1"));
    EXPECT_TRUE(validateOp(kWlanState, "wlan999:1"));
    EXPECT_FALSE(validateOp(kWlanState, "em0:0"));               // wired: never
    EXPECT_FALSE(validateOp(kWlanState, "lo0:0"));
    EXPECT_FALSE(validateOp(kWlanState, "wlan:0"));
    EXPECT_FALSE(validateOp(kWlanState, "wlan0:2"));
    EXPECT_FALSE(validateOp(kWlanState, "wlan0"));
    EXPECT_FALSE(validateOp(kWlanState, "wlan0:0 destroy"));
    EXPECT_FALSE(validateOp(kWlanState, "wlan1000:0"));
    EXPECT_FALSE(validateOp(kWlanState, "wlanx:1"));
}

TEST(PrivOps, AdBlockApplyIsOnlyOnOrOff) {
    EXPECT_TRUE(knownVerb(kAdBlockApply));
    EXPECT_TRUE(validateOp(kAdBlockApply, "1"));
    EXPECT_TRUE(validateOp(kAdBlockApply, "0"));
    EXPECT_FALSE(validateOp(kAdBlockApply, ""));
    EXPECT_FALSE(validateOp(kAdBlockApply, "/etc/master.passwd"));   // never a path
    EXPECT_FALSE(validateOp(kAdBlockApply, "0.0.0.0 ads.example.com"));
}

TEST(PrivOps, PowerSuspendIsOnlyS3) {
    EXPECT_TRUE(knownVerb(kPowerSuspend));
    EXPECT_TRUE(validateOp(kPowerSuspend, "3"));
    for (const char* bad : {"", "4", "5", "S3", "3 ", "-s 5", "3;reboot"})
        EXPECT_FALSE(validateOp(kPowerSuspend, bad)) << bad;   // not hibernate, not off
}

// ── What the broker refuses to touch as root ─────────────────────────────────

TEST(PrivOps, KmodUnloadRefusesProtectedModules) {
    for (const char* m : {"mac_portacl", "mac_bsdextended", "mac_portacl.ko",          // security policy
                          "pf", "pflog", "ipfw", "ipfilter", "ipfw.ko",                 // packet filters
                          "drm", "drm2", "i915kms", "amdgpu", "linuxkpi", "nvidia-modeset",   // GPU
                          "evdev", "hidbus", "hkbd", "hms", "ukbd", "psm", "kbdmux"})        // input
        EXPECT_FALSE(validateOp(kKmodUnload, m)) << m;
    // Ordinary modules still can be unloaded.
    EXPECT_TRUE(validateOp(kKmodUnload, "ichsmb"));
    EXPECT_TRUE(validateOp(kKmodUnload, "if_wg"));
    EXPECT_TRUE(validateOp(kKmodUnload, "pflash"));   // a "pf" prefix alone isn't a filter
}

TEST(PrivOps, ServiceStopRefusesSecurityServices) {
    for (const char* svc : {"xsessiond", "seatd", "auditd", "blacklistd"}) {
        EXPECT_FALSE(validateOp(kServiceStop, svc)) << svc;
        EXPECT_FALSE(validateOp(kServiceStart, svc)) << svc;
    }
    EXPECT_TRUE(validateOp(kServiceStop, "sshd"));
}

// Property: whatever validateOp accepts can never be read as an option, name a
// path, or carry a shell metacharacter or control character — for every verb,
// over many random arguments. (resolv.conf's body is the one multi-line arg;
// its lines are checked as nameserver lines instead.)
TEST(PrivOps, UpdatesTakeNothingFromTheCaller) {
    for (const char* verb : {kUpdateCheck, kUpdateInstall, kSharesInstall}) {
        EXPECT_TRUE(knownVerb(verb));
        EXPECT_TRUE(validateOp(verb, "1"));
        for (const char* arg : {"", "0", "11", "freebsd-x", "-r", "/tmp/x.pkg"}) EXPECT_FALSE(validateOp(verb, arg)) << arg;
    }
}

TEST(PrivOps, UsbEjectTakesOnlyAnAddress) {
    EXPECT_TRUE(knownVerb(kUsbEject));
    EXPECT_TRUE(validateOp(kUsbEject, "0.4"));
    EXPECT_TRUE(validateOp(kUsbEject, "1.127"));
    for (const char* bad : {"", "0.1", "0.0", "0.128", "256.2", "0", "0.", ".4", "0.4 ", "00.4", "0.04", "da0",
                            "ugen0.4", "-1.4", "0.4;x", "0.4.5", "0.1234"})
        EXPECT_FALSE(validateOp(kUsbEject, bad)) << bad;
}

TEST(PrivOps, WifiNamesTravelAsHex) {
    EXPECT_TRUE(validateOp(kWifiForget, "486f6d65"));
    EXPECT_TRUE(validateOp(kWifiForget, std::string(64, 'a')));
    EXPECT_FALSE(validateOp(kWifiForget, std::string(66, 'a')));
    for (const char* bad : {"", "4", "486", "Home", "48 6f", "486F", "0:486f"}) EXPECT_FALSE(validateOp(kWifiForget, bad)) << bad;
    EXPECT_TRUE(validateOp(kWifiAuto, "0:486f6d65"));
    EXPECT_TRUE(validateOp(kWifiAuto, "1:486f6d65"));
    for (const char* bad : {"", "1", "1:", "2:486f", "1486f", "486f6d65", "1:48g0"}) EXPECT_FALSE(validateOp(kWifiAuto, bad)) << bad;
}

TEST(PrivOps, ASavedNetworkIsHexOnly) {
    const std::string key(64, 'a');
    EXPECT_TRUE(validateOp(kWifiSave, "486f6d65:" + key));
    EXPECT_TRUE(validateOp(kWifiSave, "486f6d65:"));                  // open
    for (const std::string& bad : {std::string(), std::string(":"), ":" + key, std::string("486f6d65"),
                                   "486f6d65:" + key + "aa", "486f6d65:" + key.substr(2), "Home:" + key,
                                   "486f6d65:" + key.substr(1) + "\n", "486f6d65:" + key + ":", "486f6d65:" + key.substr(1) + "}",
                                   std::string(66, 'a') + ":" + key})
        EXPECT_FALSE(validateOp(kWifiSave, bad)) << bad;
}

TEST(PrivOps, PowerOffAndRestartTakeNothing) {
    for (const char* verb : {kPowerOff, kPowerRestart}) {
        EXPECT_TRUE(validateOp(verb, "1"));
        for (const char* bad : {"", "0", "11", "now", "-r", "1 ", "recovery ", "Recovery"}) EXPECT_FALSE(validateOp(verb, bad)) << verb << bad;
    }
    EXPECT_TRUE(validateOp(kPowerRestart, "recovery"));       // (into Recovery, once)
    EXPECT_FALSE(validateOp(kPowerOff, "recovery"));
}

TEST(PrivOps, AcceptedArgumentsAreAlwaysInert) {
    const char* verbs[] = {kFirewallEnable, kKmodUnload, kServiceStart, kServiceStop,
                           kZfsScrub, kBeActivate, kBeDestroy, kJailRemove, kFirewallBlockIn,
                           kWlanState, kAdBlockApply, kResolvConfWrite};
    const std::string alphabet = "abcwlanpfmac_0123456789.:-/ \t\n;|&$`'\"\\*?<>()";
    uint32_t seed = 20261103;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    int accepted = 0;
    for (const char* verb : verbs) {
        for (int i = 0; i < 20000; ++i) {
            std::string arg;
            size_t len = rnd() % 12;
            if (std::string_view(verb) == kResolvConfWrite) arg = "nameserver ";
            for (size_t k = 0; k < len; ++k) arg += alphabet[rnd() % alphabet.size()];
            if (!validateOp(verb, arg)) continue;
            ++accepted;
            if (std::string_view(verb) == kResolvConfWrite) {
                EXPECT_EQ(arg.find_first_of(";|&$`'\"\\*?<>()"), std::string::npos) << arg;
                continue;
            }
            EXPECT_NE(arg.front(), '-') << verb << ": " << arg;
            EXPECT_EQ(arg.find('/'), std::string::npos) << verb << ": " << arg;
            EXPECT_EQ(arg.find_first_of(" \t\n;|&$`'\"\\*?<>()"), std::string::npos) << verb << ": " << arg;
        }
    }
    EXPECT_GT(accepted, 100);   // the generator does reach the accepting paths
}

// ── disk.*, power.profile, vpn.*, zfs.snapshot ────────────────────────────────

TEST(PrivOps, DisksByNameOnly) {
    for (const char* v : {kDiskMount, kDiskUnmount}) {
        EXPECT_TRUE(knownVerb(v));
        EXPECT_TRUE(validateOp(v, "da0s1"));
        for (const char* a : {"", "/dev/da0s1", "../da0", "da0s1 /etc", "-a0", "msdosfs/X"}) EXPECT_FALSE(validateOp(v, a)) << v << " " << a;
    }
    EXPECT_TRUE(validateOp(kDiskFormat, "da0s1:ufs:data"));
    for (const char* a : {"", "da0s1", "da0s1:ext4:", "da0s1:ufs:-N", "da0s1:ufs:x y"}) { EXPECT_FALSE(validateOp(kDiskFormat, a)) << a; EXPECT_FALSE(validateOp(kDiskErase, a)) << a; }
    EXPECT_TRUE(validateOp(kDiskErase, "da0:fat32:"));
}

TEST(PrivOps, ProfileVpnAndSnapshot) {
    for (const char* a : {"performance", "balanced", "saver"}) EXPECT_TRUE(validateOp(kPowerProfile, a));
    for (const char* a : {"", "50", "emergency"}) EXPECT_FALSE(validateOp(kPowerProfile, a)) << a;
    for (const char* v : {kVpnUp, kVpnDown}) {
        EXPECT_TRUE(validateOp(v, "wg0"));
        EXPECT_TRUE(validateOp(v, ""));
        for (const char* a : {"../wg0", "-x", "wg0 up", "wg0;id"}) EXPECT_FALSE(validateOp(v, a)) << a;
    }
    const std::string conf = "wg0\n[Interface]\nPrivateKey=YAnz5TF+lXXJte14tji3zlMNq+hd2rYUIgJBgB3fBmk=\nAddress=10.0.0.2/24\n"
                             "[Peer]\nPublicKey=xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=\nAllowedIPs=10.0.0.0/24\n";
    EXPECT_TRUE(validateOp(kVpnImport, conf));
    EXPECT_FALSE(validateOp(kVpnImport, conf + "PostUp=id\n"));
    EXPECT_TRUE(validateOp(kZfsSnapshot, "1"));
    for (const char* a : {"", "zroot", "zroot/home@x"}) EXPECT_FALSE(validateOp(kZfsSnapshot, a)) << a;
}

// ── Accounts (#37) ──
namespace acc = fbx::xserver::accounts;

TEST(PrivOps, AccountActionsTakeOnlyWhatTheySay) {
    EXPECT_TRUE(validateOp(kAccountPicture, "1"));
    EXPECT_TRUE(validateOp(kAccountPicture, "0"));
    for (const char* a : {"", "2", "/etc/passwd", "1 "}) EXPECT_FALSE(validateOp(kAccountPicture, a)) << a;
    EXPECT_TRUE(validateOp(kAccountName, "Sam Lee"));
    EXPECT_TRUE(validateOp(kAccountName, "Jos\xc3\xa9 \xea\xb9\x80"));   // (accents, Hangul)
    for (const char* a : {"", "Sam:Lee", "Sam,Room 4", "Sam\nroot::0:0", " Sam", "Sam\t"})
        EXPECT_FALSE(validateOp(kAccountName, a)) << a;
    EXPECT_FALSE(validateOp(kAccountName, std::string(65, 'a')));
    EXPECT_TRUE(validateOp(kAccountPassword, "old one\nnew one"));
    for (const char* a : {"", "no line end", "\nnew", "old\n", "old\nnew\nmore", "old\nn\x01"})
        EXPECT_FALSE(validateOp(kAccountPassword, a)) << a;
    EXPECT_TRUE(validateOp(kAccountAdd, "alex:0:Alex Kim\nsecret"));
    EXPECT_TRUE(validateOp(kAccountAdd, "jo_2:1:Jo\nsecret"));
    for (const char* a : {"alex:0:Alex Kim", "alex:2:Alex\nx", "Alex:0:Alex\nx", "-alex:0:A\nx", "root:1:Root\nx",
                          "al/ex:0:A\nx", "alex:0:\nx", "alex:0:A:b\nx", "alex::A\nx", "alex:0:A\n", "abcdefghijklmnopq:0:A\nx"})
        EXPECT_FALSE(validateOp(kAccountAdd, a)) << a;
    EXPECT_TRUE(validateOp(kAccountRemove, "alex:0"));
    EXPECT_TRUE(validateOp(kAccountRemove, "alex:1"));
    for (const char* a : {"alex", "alex:2", ":1", "root:0", "../x:1", "alex:1:1"}) EXPECT_FALSE(validateOp(kAccountRemove, a)) << a;
    EXPECT_TRUE(carriesPassword(kAccountPassword));
    EXPECT_TRUE(carriesPassword(kAccountAdd));
    EXPECT_FALSE(carriesPassword(kAccountName));
}

TEST(PrivOps, AccountPicturesArePngOrJpegOnly) {
    const uint8_t png[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0};
    const uint8_t jpg[] = {0xff, 0xd8, 0xff, 0xe0};
    const uint8_t svg[] = {'<', 's', 'v', 'g', '>', 0, 0, 0};
    EXPECT_TRUE(acc::pictureKind(png, sizeof(png)));
    EXPECT_TRUE(acc::pictureKind(jpg, sizeof(jpg)));
    EXPECT_FALSE(acc::pictureKind(svg, sizeof(svg)));
    EXPECT_FALSE(acc::pictureKind(png, 4));
}

TEST(PrivOps, WhoMayRemoveWhom) {
    const auto all = acc::readPasswd(
        "root:*:0:0:Charlie &:/root:/bin/sh\n"
        "daemon:*:1:1:Owner of many system processes:/root:/usr/sbin/nologin\n"
        "sam:*:1001:1001:Sam Lee,Room 4:/home/sam:/bin/sh\n"
        "alex:*:1002:1002:Alex Kim:/home/alex:/bin/sh\n"
        "jo:*:1003:1003:Jo:/home/jo:/usr/sbin/nologin\n");
    ASSERT_EQ(all.size(), 5u);
    EXPECT_EQ(acc::byLogin(all, "sam")->full_name, "Sam Lee");
    EXPECT_FALSE(acc::isPerson(*acc::byLogin(all, "daemon")));
    EXPECT_FALSE(acc::isPerson(*acc::byLogin(all, "jo")));
    const auto admins = acc::admins("wheel:*:0:root,sam\nstaff:*:20:alex\n", all);
    const auto& sam = *acc::byLogin(all, "sam");
    const auto& alex = *acc::byLogin(all, "alex");
    EXPECT_EQ(acc::mayRemove(sam, "alex", all, admins), acc::Refusal::None);
    EXPECT_EQ(acc::mayRemove(sam, "sam", all, admins), acc::Refusal::Self);
    EXPECT_EQ(acc::mayRemove(sam, "daemon", all, admins), acc::Refusal::NoSuchPerson);
    EXPECT_EQ(acc::mayRemove(sam, "jo", all, admins), acc::Refusal::NoSuchPerson);
    EXPECT_EQ(acc::mayRemove(alex, "sam", all, admins), acc::Refusal::NotAdmin);
}

TEST(PrivOps, WhatOnlyAnAdministratorMayDo) {
    for (const char* v : {kUpdateInstall, kSharesInstall, kResolvConfWrite, kFirewallEnable, kFirewallBlockIn, kAdBlockApply,
                          kKmodUnload, kServiceStart, kServiceStop, kZfsScrub, kBeActivate, kBeDestroy,
                          kJailRemove, kVpnImport, kAccountAdd, kAccountRemove})
        EXPECT_FALSE(needsAdministrator(v).empty()) << v;
    // The person's at the screen, as on a laptop.
    for (const char* v : {kPowerSuspend, kPowerOff, kPowerRestart, kPowerProfile, kWlanState, kWifiSave,
                          kWifiForget, kWifiAuto, kVpnUp, kVpnDown, kUsbEject, kMediaGrant,
                          kDiskMount, kDiskUnmount, kDiskFormat, kDiskErase, kZfsSnapshot, kUpdateCheck,
                          kAccountPicture, kAccountName, kAccountPassword})
        EXPECT_TRUE(needsAdministrator(v).empty()) << v;
    EXPECT_EQ(needsAdministrator(kUpdateInstall), "install updates");
    EXPECT_TRUE(needsAdministrator("no.such").empty());
}

TEST(PrivOps, AccountCommandLinesAreFixed) {
    const acc::NewPerson p{"alex", true, "Alex Kim", "secret"};
    const auto a = acc::addArgv({}, p);
    EXPECT_EQ(a, (std::vector<std::string>{"pw", "useradd", "-n", "alex", "-m", "-M", "0700", "-c", "Alex Kim", "-s", "sh", "-G", "wheel,video", "-h", "0"}));
    EXPECT_EQ(acc::addArgv({}, {"jo", false, "Jo", "x"}),
              (std::vector<std::string>{"pw", "useradd", "-n", "jo", "-m", "-M", "0700", "-c", "Jo", "-s", "sh", "-G", "video", "-h", "0"}));
    for (const auto& s : a) EXPECT_EQ(s.find("secret"), std::string::npos);   // (the password goes on standard input)
    EXPECT_EQ(acc::removeArgv({"/t/etc", "/t/home"}, "alex", true),
              (std::vector<std::string>{"pw", "-V", "/t/etc", "userdel", "-n", "alex", "-r"}));
    EXPECT_EQ(acc::nameArgv({}, "sam", "Sam Q"), (std::vector<std::string>{"pw", "usermod", "-n", "sam", "-c", "Sam Q"}));
}
TEST(PrivOps, InstallTakesOnlyWholeSafeAnswers) {
    using namespace fbx::xserver::privops;
    const std::string good = "disk=nda0\ndisk_bytes=256060514304\nlogin=sam\nfull_name=Sam Lee\npassword_hash=$6$abcdefgh$" + std::string(86, 'x') +
                             "\nroot_password=0\nhostname=freebsd-x\nkeyboard=us:dvorak\nlocale=ko_KR.UTF-8\ntimezone=Asia/Seoul\n";
    EXPECT_TRUE(validateOp(kInstallStart, good));
    EXPECT_TRUE(knownVerb(kInstallStart) && knownVerb(kInstallCancel));
    EXPECT_TRUE(carriesPassword(kInstallStart));
    EXPECT_FALSE(needsAdministrator(kInstallStart).empty());
    EXPECT_FALSE(needsAdministrator(kInstallCancel).empty());
    EXPECT_FALSE(validateOp(kInstallStart, ""));
    EXPECT_FALSE(validateOp(kInstallStart, good + "packages=/tmp/mine\n"));
    EXPECT_FALSE(validateOp(kInstallStart, good + "disk=ada0\n"));
    for (auto [from, to] : {std::pair{"nda0", "../nda0"}, {"=sam", "=root"}, {"Sam Lee", "Sam\rLee"}, {"$6$", "plain"},
                            {"freebsd-x", "a\"b"}, {"Asia/Seoul", "../x"}, {"256060514304", "1000"}}) {
        std::string bad = good;
        bad.replace(bad.find(from), std::string(from).size(), to);
        EXPECT_FALSE(validateOp(kInstallStart, bad)) << to;
    }
    EXPECT_TRUE(validateOp(kInstallCancel, "1"));
    EXPECT_FALSE(validateOp(kInstallCancel, ""));
}

TEST(PrivOps, TheDisksPassword) {
    using namespace fbx::xserver::privops;
    EXPECT_TRUE(knownVerb(kDiskPassword));
    EXPECT_TRUE(carriesPassword(kDiskPassword));
    EXPECT_FALSE(needsAdministrator(kDiskPassword).empty());
    EXPECT_TRUE(validateOp(kDiskPassword, ""));                              // is it encrypted?
    EXPECT_TRUE(validateOp(kDiskPassword, "battery staple\ncorrect horse"));
    for (const char* a : {"battery staple", "battery staple\n", "\ncorrect horse", "battery staple\nshort",
                          "battery staple\ncorrect\nhorse", "battery staple\n\xec\x95\x94\xed\x98\xb8\xec\x95\x94"})
        EXPECT_FALSE(validateOp(kDiskPassword, a)) << a;
}

// ── printer.add ───────────────────────────────────────────────────────────────

TEST(PrivOps, APrinterByIppAtAnAddress) {
    const auto ok = [](const std::string& name, const std::string& uri, const std::string& shown = "Hall", const std::string& place = "") {
        return validateOp(kPrinterAdd, name + "\n" + uri + "\n" + shown + "\n" + place);
    };
    const std::string good = "ipps://192.168.0.9:631/ipp/print";
    EXPECT_TRUE(ok("Hall_Printer", good, "Hall Printer", "2nd floor"));
    EXPECT_TRUE(ok("Hall", "ipp://10.0.0.3:80/printers/a-1"));
    for (const char* bad : {"", "-x", "a b", "a/b", "a;b", "$(x)", "a\nb"}) EXPECT_FALSE(ok(bad, good)) << bad;
    for (const char* bad : {"", "file:///etc/passwd", "socket://192.168.0.9:9100/x", "lpd://192.168.0.9:515/x", "http://192.168.0.9:631/ipp",
                            "ipp://printer.local:631/ipp/print", "ipp://127.0.0.1:631/ipp/print", "ipp://0.0.0.0:631/x", "ipp://224.0.0.251:631/x",
                            "ipp://192.168.0.9/ipp/print", "ipp://192.168.0.9:0/x", "ipp://192.168.0.9:70000/x", "ipp://192.168.0.9:631/", "ipp://192.168.0.9:631",
                            "ipp://192.168.0.9:631/../x", "ipp://192.168.0.9:631/a?b=c", "ipp://192.168.0.9:631/a b", "ipp://u@192.168.0.9:631/x", "ipp://192.168.0.9:/x"})
        EXPECT_FALSE(ok("Hall", bad)) << bad;
    EXPECT_FALSE(ok("Hall", good, "two\nlines", "x"));           // five lines
    EXPECT_FALSE(ok("Hall", good, "a\x1b[0m"));
    EXPECT_FALSE(ok("Hall", good, std::string(300, 'a')));
    EXPECT_FALSE(validateOp(kPrinterAdd, "Hall\n" + good));
    EXPECT_EQ("add a printer", needsAdministrator(kPrinterAdd));
}
