// Pure parsers/validators for NetworkShare(s), VirtualMachines, Containers.

#include "xserver/infra_parse.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::infra;

TEST(InfraShares, ParsesSmbAndNfsSpecs) {
    Share s;
    ASSERT_TRUE(parseSpec("//GUEST@NAS/MEDIA", "smbfs", s));
    EXPECT_EQ(s.protocol, kSmb);
    EXPECT_EQ(s.user, "GUEST");
    EXPECT_EQ(s.host, "NAS");
    EXPECT_EQ(s.share, "/MEDIA");
    ASSERT_TRUE(parseSpec("//fileserver/docs/2026", "smbfs", s));
    EXPECT_EQ(s.user, "");
    EXPECT_EQ(s.share, "/docs/2026");
    ASSERT_TRUE(parseSpec("nas.lan:/export/home", "nfs", s));
    EXPECT_EQ(s.protocol, kNfs);
    EXPECT_EQ(s.host, "nas.lan");
    EXPECT_EQ(s.share, "/export/home");
    EXPECT_FALSE(parseSpec("/dev/ada0p2", "ufs", s));
    EXPECT_FALSE(parseSpec("nas:relative", "nfs", s));
    EXPECT_FALSE(parseSpec("//nas", "smbfs", s));
}

TEST(InfraShares, MountedFirstThenUnmountedFstab) {
    auto shares = collectShares(
        "nas:/export/media\t/mnt/media\tnfs\trw\t0\t0\n"
        "zroot/usr/home\t/usr/home\tzfs\trw\t0\t0\n",
        "# Device\tMountpoint\tFStype\tOptions\tDump\tPass#\n"
        "/dev/gpt/efiboot0\t/boot/efi\tmsdosfs\trw\t2\t2\n"
        "nas:/export/media\t/mnt/media\tnfs\trw,noauto\t0\t0\n"
        "//me@nas/backup  /mnt/backup  smbfs  rw,noauto  0  0\n");
    ASSERT_EQ(shares.size(), 2u);
    EXPECT_EQ(shares[0].mountpoint, "/mnt/media");
    EXPECT_TRUE(shares[0].mounted);                  // not duplicated from fstab
    EXPECT_EQ(shares[1].mountpoint, "/mnt/backup");
    EXPECT_FALSE(shares[1].mounted);
    EXPECT_EQ(shares[1].protocol, kSmb);
    EXPECT_TRUE(collectShares("", "").empty());
    EXPECT_EQ(shareId("/mnt/media"), shareId("/mnt/media"));
    EXPECT_NE(shareId("/mnt/media"), shareId("/mnt/backup"));
}

TEST(InfraShares, ArgumentValidation) {
    EXPECT_TRUE(validHost("nas.lan"));
    EXPECT_TRUE(validHost("192.168.0.10"));
    EXPECT_TRUE(validHost("fe80::1"));
    EXPECT_FALSE(validHost("-oexec=/bin/sh"));
    EXPECT_FALSE(validHost("nas lan"));
    EXPECT_FALSE(validHost(""));
    EXPECT_TRUE(validSharePath("/export/media"));
    EXPECT_FALSE(validSharePath("export"));
    EXPECT_FALSE(validSharePath("/export/../etc"));
    EXPECT_FALSE(validSharePath("/a b"));
    EXPECT_TRUE(validUser(""));
    EXPECT_TRUE(validUser("wheel"));
    EXPECT_FALSE(validUser("-N"));
    EXPECT_FALSE(validUser("me@nas"));
}

