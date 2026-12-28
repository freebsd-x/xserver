// Which disks a USB drive is, and when it must not be switched off.
#include "xserver/usb_eject.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::usbeject;
using V = std::vector<std::string>;

TEST(UsbEject, TheDriveIsFoundByItsUsbAddress) {
    const char* loc = "bus=0 hubaddr=1 port=3 devaddr=4 interface=0 ugen=ugen0.4";
    EXPECT_TRUE(locationIs(loc, 0, 4));
    EXPECT_FALSE(locationIs(loc, 0, 40));
    EXPECT_FALSE(locationIs(loc, 1, 4));
    EXPECT_FALSE(locationIs("ugen=ugen0.41", 0, 4));
    EXPECT_FALSE(locationIs("", 0, 4));
}

TEST(UsbEject, OnlyDisksOnThatDrivesOwnControllerCount) {
    const char* list =
        "scbus0 on ahcich0 bus 0:\n"
        "<Samsung SSD 860 RVT01B6Q>         at scbus0 target 0 lun 0 (pass0,ada0)\n"
        "<>                                 at scbus0 target -1 lun ffffffff ()\n"
        "scbus1 on umass-sim0 bus 0:\n"
        "<SanDisk Ultra 1.00>               at scbus1 target 0 lun 0 (da0,pass1)\n"
        "<SanDisk Ultra (a) 1.00>           at scbus1 target 0 lun 1 (pass2,da1)\n"
        "scbus2 on umass-sim1 bus 1:\n"
        "<HL-DT-ST DVDRAM>                  at scbus2 target 0 lun 0 (cd0,pass3)\n"
        "scbus3 on umass-sim10 bus 10:\n"
        "<Other Disk 1.00>                  at scbus3 target 0 lun 0 (da2,pass4)\n"
        "scbus-1 on xpt0 bus 0:\n"
        "<>                                 at scbus-1 target -1 lun ffffffff (xpt0)\n";
    EXPECT_EQ(disksOn(list, 0), (V{"da0", "da1"}));
    EXPECT_EQ(disksOn(list, 1), (V{"cd0"}));
    EXPECT_EQ(disksOn(list, 10), (V{"da2"}));
    EXPECT_EQ(disksOn(list, 2), V{});
    EXPECT_EQ(usbDisks(list), (V{"da0", "da1", "cd0", "da2"}));     // (and none of another bus)
    EXPECT_EQ(usbDisks(""), V{});
    EXPECT_EQ(disksOn("", 0), V{});
}

TEST(UsbEject, EverythingMadeFromTheDiskIsFound) {
    const char* conf =
        "0 DISK ada0 256060514304 512 hd 16 sc 63\n"
        "1 PART ada0p1 272629760 512 i 1 o 20480 ty efi xs GPT xt c12a7328\n"
        "2 LABEL gpt/efiboot0 272629760 512 i 0 o 0\n"
        "0 DISK da0 31457280000 512 hd 255 sc 63\n"
        "1 PART da0s1 31456231424 512 i 1 o 1048576 ty fat32lba xs MBR xt 12\n"
        "2 LABEL msdosfs/STICK 31456231424 512 i 0 o 0\n"
        "0 DISK da01 1 512\n";
    EXPECT_EQ(providersOf(conf, "da0"), (V{"da0", "da0s1", "msdosfs/STICK"}));
    EXPECT_EQ(providersOf(conf, "da1"), V{});
}

TEST(UsbEject, ADiskInUseStaysOn) {
    EXPECT_TRUE(idleMode("Geom name: da0\nProviders:\n1. Name: da0\n   Mediasize: 1 (1B)\n   Mode: r0w0e0\n   descr: x\n"));
    // A ZFS pool or an encrypted volume on it, swap, a program reading it.
    EXPECT_FALSE(idleMode("   Mode: r2w2e3\n"));
    EXPECT_FALSE(idleMode("   Mode: r1w1e0\n"));
    EXPECT_FALSE(idleMode("   Mode: r1w0e0\n"));
    EXPECT_FALSE(idleMode("   Mode: r0w0e0\n   Mode: r1w0e0\n"));
    EXPECT_FALSE(idleMode("")) << "no answer isn't a yes";
}

TEST(UsbEject, OnlyTheFolderMadeForItGoesWithIt) {
    EXPECT_TRUE(ownFolder("/media/da0", "/dev/da0"));
    EXPECT_TRUE(ownFolder("/media/da0s1", "/dev/da0s1"));
    for (const char* other : {"/media/STICK", "/media/da0s1", "/media/da0/", "/media/da0/x", "/media/", "/media", "/mnt", "/mnt/da0", "/home/me/da0", ""})
        EXPECT_FALSE(ownFolder(other, "/dev/da0")) << other;
    EXPECT_FALSE(ownFolder("/media/ufs/data", "/dev/ufs/data"));
    EXPECT_FALSE(ownFolder("/media/..", "/dev/.."));
    EXPECT_FALSE(ownFolder("/media/", "/dev/"));
    EXPECT_FALSE(ownFolder("/media/da0", "da0"));
}

TEST(UsbEject, SystemFilesystemsAreNeverUnmounted) {
    for (const char* sys : {"/", "/usr", "/boot/efi", "/home", "/var", "/mntx", "/media", "/mediafiles/x", ""}) {
        EXPECT_FALSE(mayUnmount(sys, 0, 1001)) << sys;
        EXPECT_FALSE(mayUnmount(sys, 0, 0)) << sys;
    }
    EXPECT_TRUE(mayUnmount("/mnt", 0, 1001));
    EXPECT_TRUE(mayUnmount("/mnt/stick", 0, 1001));
    EXPECT_TRUE(mayUnmount("/media/STICK", 0, 1001));
    EXPECT_TRUE(mayUnmount("/home/me/stick", 1001, 1001)) << "mounted by the person asking";
    EXPECT_FALSE(mayUnmount("/home/you/stick", 1002, 1001));
}
