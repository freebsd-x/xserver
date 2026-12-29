// What xsessiond may mount, unmount and format: each refusal here is the safety of
// somebody's disk.
#include "xserver/disk_password.h"
#include "xserver/disk_ops.h"
#include "shared/file_systems.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::diskops;

namespace {
// A FreeBSD laptop's disk: ZFS root, swap, the EFI partition mounted.
constexpr const char* kSystem =
    "0 DISK nda0 256060514304 512 hd 0 sc 0\n"
    "1 PART nda0p4 253639000064 512 i 4 o 2421161984 ty freebsd-zfs xs GPT\n"
    "1 PART nda0p3 2147483648 512 i 3 o 273678336 ty freebsd-swap xs GPT\n"
    "1 PART nda0p2 524288 512 i 2 o 272650240 ty freebsd-boot xs GPT\n"
    "2 LABEL gpt/gptboot0 524288 512 i 0 o 0\n"
    "1 PART nda0p1 272629760 512 i 1 o 20480 ty efi xs GPT\n"
    "2 LABEL gpt/efiboot0 272629760 512 i 0 o 0\n"
    "0 DISK da0 31457280 512 hd 255 sc 63\n"
    "1 PART da0s1 31457000 512 i 1 o 63 ty fat32lba xs MBR\n"
    "2 LABEL msdosfs/STICK 31457000 512 i 0 o 0\n"
    "1 PART da0s2 1000 512 i 2 o 63 ty freebsd xs MBR\n"
    "2 PART da0s2a 1000 512 i 1 o 0 ty freebsd-ufs xs BSD\n"
    "0 DISK da1 31457280 512 hd 255 sc 63\n"
    "1 LABEL msdosfs/WHOLE 31457280 512 i 0 o 0\n"
    "0 MD md0 1048576 512 u 0\n";
constexpr const char* kSystemModes =
    "Geom name: nda0\nProviders:\n1. Name: nda0p1\n   Mode: r1w1e2\n2. Name: nda0p2\n   Mode: r0w0e0\n"
    "3. Name: nda0p3\n   Mode: r1w1e0\n4. Name: nda0p4\n   Mode: r1w1e1\nConsumers:\n1. Name: nda0\n   Mode: r3w3e6\n";
const std::map<std::string, bool> kStickIdle{{"da0", true}, {"da0s1", true}, {"da0s2", true}, {"da0s2a", true}};
const std::vector<Mounted> kRoot{{"zroot/ROOT/default", "/", 0}, {"gpt/efiboot0", "/boot/efi", 0}};

May may(const char* dev, const std::map<std::string, bool>& modes, std::vector<Mounted> mounts = {}) {
    mounts.insert(mounts.end(), kRoot.begin(), kRoot.end());
    return mayUse(locate(kSystem, dev), dev, modes, mounts, 1001);
}
}  // namespace

TEST(DiskOps, TheSystemsDiskIsNeverTouched) {
    const auto modes = idle(kSystemModes);
    ASSERT_EQ(modes.size(), 5u);
    EXPECT_FALSE(modes.at("nda0"));
    EXPECT_TRUE(modes.at("nda0p2"));
    for (const char* dev : {"nda0p1", "nda0p2", "nda0p3", "nda0p4"}) {
        EXPECT_EQ(may(dev, modes), May::SystemDisk) << dev;      // p2 is idle, and no less the system's
        // Nothing mounted from it that we'd know: swap and the pool still say so.
        EXPECT_EQ(mayUse(locate(kSystem, dev), dev, modes, {}, 1001), May::SystemDisk) << dev;
    }
    EXPECT_EQ(may("nda0", modes), May::NoSuchPartition);         // it has partitions
}

TEST(DiskOps, AnUnusedStickMay) {
    EXPECT_EQ(may("da0s1", kStickIdle), May::Yes);
    EXPECT_EQ(may("da0s2a", kStickIdle), May::Yes);
    EXPECT_EQ(may("da1", {{"da1", true}}), May::Yes);            // not divided: the disk itself
    EXPECT_EQ(may("da0s2", kStickIdle), May::NoSuchPartition);   // divided further
    for (const char* dev : {"da0", "da9", "md0", "msdosfs/STICK", "gpt/efiboot0"})
        EXPECT_EQ(may(dev, kStickIdle), May::NoSuchPartition) << dev;
}

TEST(DiskOps, AWholeDisk) {
    const auto may = [](const char* disk, const std::map<std::string, bool>& modes, std::vector<Mounted> mounts = {}, uint32_t by = 1001, const std::string& conf = kSystem) {
        mounts.insert(mounts.end(), kRoot.begin(), kRoot.end());
        return mayErase(locateDisk(conf, disk), modes, mounts, by);
    };
    const auto place = locateDisk(kSystem, "da0");
    EXPECT_EQ(place.names, (std::vector<std::string>{"da0", "da0s1", "msdosfs/STICK", "da0s2", "da0s2a"}));
    EXPECT_EQ(place.tables, (std::vector<std::string>{"da0", "da0s2"}));
    EXPECT_EQ(may("da0", kStickIdle), May::Yes);
    EXPECT_EQ(may("da1", {{"da1", true}}), May::Yes);                       // no partitions: it too
    // The system's: whatever of it is open, and with nothing known to be mounted.
    EXPECT_EQ(may("nda0", idle(kSystemModes)), May::SystemDisk);
    EXPECT_EQ(mayErase(locateDisk(kSystem, "nda0"), idle(kSystemModes), {}, 1001), May::SystemDisk);
    const std::map<std::string, bool> quiet{{"nda0", true}, {"nda0p1", true}, {"nda0p2", true}, {"nda0p3", true}, {"nda0p4", true}};
    EXPECT_EQ(may("nda0", quiet), May::SystemDisk);                         // its start-up partition is mounted
    // One partition of it open, mounted by whom it may, by another, or not known of: no.
    for (const char* dev : {"da0", "da0s1", "da0s2", "da0s2a"}) {
        auto m = kStickIdle;
        m[dev] = false;
        EXPECT_EQ(may("da0", m), May::SystemDisk) << dev;
        m.erase(dev);
        EXPECT_EQ(may("da0", m), May::SystemDisk) << dev;
    }
    EXPECT_EQ(may("da0", kStickIdle, {{"msdosfs/STICK", "/media/da0s1", 0}}), May::InUse);
    EXPECT_EQ(may("da0", kStickIdle, {{"da0s2a", "/usr/local", 0}}), May::SystemDisk);
    EXPECT_EQ(may("da0", {}), May::SystemDisk);
    // An encrypted volume or a mirror made from it.
    std::string eli = kSystem;
    eli.insert(eli.find("1 PART da0s2 "), "2 ELI da0s1.eli 31457000 4096 i 0 o 0\n");
    EXPECT_EQ(may("da0", kStickIdle, {}, 1001, eli), May::SystemDisk);
    // Only a disk, by its name.
    for (const char* dev : {"da0s1", "da9", "md0", "msdosfs/WHOLE", "", "../da0", "nda0p4"})
        EXPECT_EQ(may(dev, kStickIdle), May::NoSuchPartition) << dev;
}

TEST(DiskOps, HowItsDividedAnew) {
    const auto is = [](const char* fs, uint64_t bytes, uint32_t sector = 512) {
        const auto d = divide(fs, bytes, sector);
        return std::string(d.scheme) + " " + d.type + " " + d.ending;
    };
    EXPECT_EQ(is("fat32", 15931539456), "mbr fat32lba s1");
    EXPECT_EQ(is("xtfs", 15931539456), "gpt !f355a792-b5bb-4611-9349-884e4cbbdacb p1");   // (docs/xtfs.md)
    EXPECT_EQ(is("ufs", 15931539456), "mbr freebsd s1");
    EXPECT_EQ(is("fat32", 512ull * 0xFFFFFFFF), "mbr fat32lba s1");
    EXPECT_EQ(is("fat32", 512ull * 0x100000000), "gpt ms-basic-data p1");
    EXPECT_EQ(is("xtfs", 4000000000000), "gpt !f355a792-b5bb-4611-9349-884e4cbbdacb p1");
    EXPECT_EQ(is("ufs", 4000000000000), "gpt freebsd-ufs p1");
    EXPECT_EQ(is("fat32", 4000000000000, 4096), "mbr fat32lba s1");
}

TEST(DiskOps, NothingKnownIsNo) {
    EXPECT_EQ(may("da0s1", {}), May::SystemDisk);
    EXPECT_EQ(may("da0s1", {{"da0s1", true}}), May::SystemDisk);
    EXPECT_EQ(may("da0s1", {{"da0", true}}), May::SystemDisk);
    EXPECT_TRUE(idle("geom: No such geom\n").empty());
}

TEST(DiskOps, BesideAMountedOne) {
    std::map<std::string, bool> m = kStickIdle;
    m["da0"] = m["da0s1"] = false;
    // The stick's first partition is mounted where sticks are: its second may be used.
    for (const char* from : {"da0s1", "msdosfs/STICK"}) {
        EXPECT_EQ(may("da0s2a", m, {{from, "/media/da0s1", 0}}), May::Yes) << from;
        EXPECT_EQ(may("da0s1", m, {{from, "/media/da0s1", 0}}), May::InUse) << from;
        EXPECT_EQ(may("da0s2a", m, {{from, "/usr/local", 0}}), May::SystemDisk) << from;
        EXPECT_EQ(may("da0s2a", m, {{from, "/home/me/disk", 1001}}), May::Yes) << from;   // mounted by them
    }
    // Open, and not by any mount: swap, a pool, an encrypted volume, a program.
    EXPECT_EQ(may("da0s2a", m), May::SystemDisk);
    EXPECT_EQ(may("da0s1", m), May::InUse);
    // One mount explains itself only, not another open partition beside it.
    m["da0s2"] = m["da0s2a"] = false;
    EXPECT_EQ(may("da0s1", m, {{"msdosfs/STICK", "/media/da0s1", 0}}), May::SystemDisk);
}

TEST(DiskOps, Names) {
    for (const char* s : {"da0", "da0s1", "nda1p2", "ada0s1a", "mmcsd0s1"}) EXPECT_TRUE(deviceName(s)) << s;
    for (const char* s : {"", "da", "0da", "../etc", "da0/..", "/dev/da0", "-f0", "da0 x", "DA0", "gpt/x0", "abcdefghijklmnop0"})
        EXPECT_FALSE(deviceName(s)) << s;
}

// Where disks are listed by their serial number too (kern.geom.label.disk_ident.enable), that label
// may come before the partitions, and has them again.
TEST(DiskOps, ADisksOwnLabelBeforeItsPartitions) {
    const std::string conf =
        "0 DISK vtbd1 1073741824 512 hd 0 sc 0\n"
        "1 LABEL diskid/DISK-BHYVE-1 1073741824 512 i 0 o 0\n"
        "2 PART diskid/DISK-BHYVE-1p1 1071644672 512 i 1 o 1048576 ty ms-basic-data xs GPT\n"
        "1 PART vtbd1p1 1071644672 512 i 1 o 1048576 ty ms-basic-data xs GPT\n";
    const Place p = locate(conf, "vtbd1p1");
    EXPECT_EQ(p.disk, "vtbd1");
    EXPECT_EQ(p.tables, (std::vector<std::string>{"vtbd1"}));
    const std::map<std::string, bool> quiet{{"vtbd1", true}, {"vtbd1p1", true}};
    EXPECT_EQ(mayUse(p, "vtbd1p1", quiet, {}, 1001), May::Yes);
    EXPECT_EQ(mayUse(p, "vtbd1p1", {{"vtbd1", false}, {"vtbd1p1", true}}, {}, 1001), May::SystemDisk);
    // Mounted by the label's name: known to be on the disk, and in use.
    EXPECT_NE(mayUse(p, "vtbd1p1", {{"vtbd1", false}, {"vtbd1p1", true}}, {{"diskid/DISK-BHYVE-1p1", "/home", 0}}, 1001), May::Yes);
    EXPECT_TRUE(locate(conf, "vtbd1").disk.empty());   // (it's divided)
}

TEST(DiskOps, Fat32ClustersOnASmallStick) {
    constexpr uint64_t MB = 1 << 20;
    EXPECT_EQ(fat32Cluster(16000 * MB, 512), 0u);               // as newfs_msdos likes
    EXPECT_EQ(fat32Cluster(2300 * MB, 512), 0u);
    for (const uint64_t mb : {2048, 1907, 1024, 512, 300}) EXPECT_EQ(fat32Cluster(mb * MB, 512), 4096u) << mb;
    EXPECT_EQ(fat32Cluster(256 * MB, 512), 2048u);
    EXPECT_EQ(fat32Cluster(128 * MB, 512), 1024u);
    EXPECT_EQ(fat32Cluster(64 * MB, 512), 512u);
    EXPECT_EQ(fat32Cluster(1024 * MB, 4096), 4096u);            // never less than a sector
    EXPECT_EQ(fat32Cluster(128 * MB, 4096), 4096u);
}

TEST(DiskOps, AnXtfsSuperblock) {
    std::string block(4096, '\0');
    EXPECT_FALSE(xtfsSuper(block));
    block.replace(0, 8, std::string("XTFSv1\0\0", 8));
    EXPECT_TRUE(xtfsSuper(block));
    block[6] = '2';                                   // (a later format, not known here)
    EXPECT_FALSE(xtfsSuper(block));
    EXPECT_FALSE(xtfsSuper(""));
    EXPECT_FALSE(xtfsSuper("XTFSv1"));
}

TEST(DiskOps, AnXtfsVolumesName) {
    EXPECT_EQ(crc32c("123456789"), 0xE3069283u);      // (the CRC's published check)
    const auto super = [](uint64_t generation, std::string_view name) {
        std::string b(4096, '\0');
        const auto put = [&](size_t at, uint64_t v, size_t n) { for (size_t i = 0; i < n; ++i) b[at + i] = static_cast<char>(v >> 8 * i); };
        b.replace(0, 8, std::string("XTFSv1\0\0", 8));
        put(12, 4096, 4);
        put(16, generation, 8);
        b.replace(96, name.size(), name);
        put(8, crc32c(b), 4);
        return b;
    };
    EXPECT_EQ(xtfsName(super(1, "Holiday"), std::string(4096, '\0')), "Holiday");
    EXPECT_EQ(xtfsName(super(3, "Old"), super(4, "새 이름")), "새 이름");   // the newer one's
    EXPECT_EQ(xtfsName(super(5, "Newer"), super(4, "Old")), "Newer");
    auto torn = super(4, "Torn");
    torn[2000] = 1;                                   // the power went while it was written
    EXPECT_EQ(xtfsName(super(3, "Good"), torn), "Good");
    EXPECT_EQ(xtfsName(super(2, "Wrong place"), {}), "");
    EXPECT_EQ(xtfsName({}, {}), "");
    EXPECT_EQ(xtfsName(super(1, std::string(64, 'x')), {}), std::string(63, 'x'));   // (64: no 0 at the end)
}

TEST(DiskOps, AStrangersVolumeName) {
    EXPECT_EQ(volumeName("A\nB\x1b[31m"), "A B [31m");
    EXPECT_EQ(volumeName("  My stick  "), "My stick");
    EXPECT_EQ(volumeName("bad \xff"), "");
    EXPECT_EQ(volumeName("\xc0\xaf"), "");            // (a longer way to write '/')
    EXPECT_EQ(volumeName("\xed\xa0\x80"), "");        // (half a UTF-16 pair)
    EXPECT_EQ(volumeName("cut \xea\xb0"), "");
    std::string korean;
    for (int i = 0; i < 25; ++i) korean += "가";
    EXPECT_EQ(volumeName(korean).size(), 63u);        // (21 of them, none in half)
}

TEST(DiskOps, WhatItsFormattedAs) {
    const std::string zeros(4096, '\0');
    const auto with = [&](std::initializer_list<std::pair<size_t, uint32_t>> words, size_t n) {
        std::string b = zeros;
        for (const auto& [at, v] : words) for (size_t i = 0; i < n; ++i) b[at + i] = static_cast<char>(v >> 8 * i);
        return b;
    };
    const auto fat = [&](uint32_t table, uint32_t sectors, uint32_t cluster, uint32_t entries) {
        std::string b = with({{11, 512}, {14, 1}, {17, entries}, {22, table}, {32, sectors & 0xFFFF}, {34, sectors >> 16}}, 2);
        b[13] = static_cast<char>(cluster);
        b[16] = 2;
        return b;
    };
    EXPECT_EQ(formattedAs("msdosfs", fat(0, 30000000, 32, 0), false), "fat32");
    EXPECT_EQ(formattedAs("msdosfs", fat(9, 2880, 1, 224), false), "fat12");         // a diskette's
    EXPECT_EQ(formattedAs("msdosfs", fat(200, 204800, 4, 512), false), "fat16");
    EXPECT_EQ(formattedAs("msdosfs", zeros, false), "msdosfs");                      // (not to be told further)
    EXPECT_EQ(formattedAs("msdosfs", "", false), "msdosfs");
    const auto ext = [&](uint32_t may, uint32_t must, uint32_t to_write) {
        return with({{1024 + 56, 0xEF53}, {1024 + 92, may}, {1024 + 96, must}, {1024 + 100, to_write}}, 4);
    };
    EXPECT_EQ(formattedAs("ext2fs", ext(0x38, 0x2, 0x3), false), "ext2");
    EXPECT_EQ(formattedAs("ext2fs", ext(0x3c, 0x2, 0x3), false), "ext3");
    EXPECT_EQ(formattedAs("ext2fs", ext(0x3c, 0x2c2, 0x46b), false), "ext4");
    EXPECT_EQ(formattedAs("ext2fs", ext(0x38, 0x2, 0x8), false), "ext4");            // (no journal, and too new for ext2)
    EXPECT_EQ(formattedAs("ext2fs", zeros, false), "ext2fs");
    for (const char* t : {"exfat", "ntfs", "ufs", "cd9660"}) EXPECT_EQ(formattedAs(t, zeros, false), t);
    EXPECT_EQ(formattedAs("msdosfs", fat(0, 30000000, 32, 0), true), "fat32");       // (formatted since: what's first counts)
    EXPECT_EQ(formattedAs("", zeros, true), "xtfs");
    EXPECT_EQ(formattedAs("", zeros, false), "none");
    auto something = zeros;
    something[4000] = 1;
    EXPECT_EQ(formattedAs("", something, false), "");
    EXPECT_EQ(formattedAs("", "", false), "");                                       // (it couldn't be read)
    EXPECT_EQ(formattedAs("a/../b", zeros, false), "");
    EXPECT_EQ(typeKey("fat32\n"), "fat32");
    EXPECT_EQ(typeKey("freebsd-ufs"), "freebsd-ufs");
    for (const char* t : {"", "../x", "a b", "FAT", "sixteen-letters-"}) EXPECT_EQ(typeKey(t), "") << t;
}

TEST(DiskOps, TheWordForIt) {
    using fbx::shared::fileSystemWord;
    EXPECT_EQ(fileSystemWord("fat32"), "FAT32");
    EXPECT_EQ(fileSystemWord("xtfs"), "XTFS");
    EXPECT_EQ(fileSystemWord("none"), "Not formatted");
    EXPECT_EQ(fileSystemWord("ms-basic-data"), "Not known");                         // (what Windows sets aside may be any of three)
    EXPECT_EQ(fileSystemWord(""), "Not known");
}

TEST(DiskOps, FormatArguments) {
    Format f;
    ASSERT_TRUE(parseFormat("da0s1:fat32:MY-STICK", f));
    EXPECT_EQ(f.dev, "da0s1"); EXPECT_EQ(f.fs, "fat32"); EXPECT_EQ(f.label, "MY-STICK");
    EXPECT_TRUE(parseFormat("da0s1:ufs:", f));
    ASSERT_TRUE(parseFormat("da0:xtfs:Stick", f));
    EXPECT_EQ(f.dev, "da0"); EXPECT_EQ(f.fs, "xtfs"); EXPECT_EQ(f.label, "Stick");
    for (const char* s : {"da0s1:xtfs", "da0s1:XTFS:", "da0s1:xtfs:-f", "da0s1:xtfs2:", "da0s1:exfat:"})
        EXPECT_FALSE(parseFormat(s, f)) << s;
    for (const char* s : {"da0s1", "da0s1:ufs", "da0s1:zfs:", "da0s1:ufs:-n", "da0s1:ufs:a b", "da0s1:ufs:a/b",
                          "da0s1:ufs:123456789012", "da0s1:ufs:a:b", "/dev/da0:ufs:", "::"})
        EXPECT_FALSE(parseFormat(s, f)) << s;
}

TEST(DiskOps, TheEncryptedPartitionUnderAPool) {
    using fbx::xserver::diskops::encryptedUnder;
    const std::string head = "zroot\t14.5G\t2.74G\t11.8G\t-\t-\t0%\t18%\t1.00x\tONLINE\t-\n";
    EXPECT_EQ(encryptedUnder(head + "\t/dev/nda0p4.eli\t14.5G\t2.74G\t11.8G\t-\t-\t0%\t18.8%\t-\tONLINE\n"), "nda0p4");
    EXPECT_EQ(encryptedUnder(head + "\t/dev/nda0p4\t14.5G\n"), "");
    EXPECT_EQ(encryptedUnder(head + "\tmirror-0\t14.5G\n\t/dev/ada0p4.eli\t-\n\t/dev/ada1p4.eli\t-\n"), "");
    EXPECT_EQ(encryptedUnder(head + "\t/dev/../x.eli\t-\n"), "");
    EXPECT_EQ(encryptedUnder(""), "");
}

// A new password for the disk: whatever goes wrong, and wherever, one that's known opens it.
struct FakeDisk {
    std::string slot[2];
    int fail_at = -1, step = 0;          // the step that fails, of those that change something
    bool half = false;                   // it fails after it wrote nonsense
    std::vector<std::string> opened_by;  // after each step: what opened it
    unsigned used() const { return (slot[0].empty() ? 0u : 1u) | (slot[1].empty() ? 0u : 2u); }
    bool opens(int s, std::string_view p) const { return !slot[s].empty() && slot[s] == p; }
    bool change(int s, std::string to) {
        const bool bad = step++ == fail_at;
        if (!bad) slot[s] = std::move(to);
        else if (half) slot[s] = "nonsense";
        opened_by.push_back(slot[0] + "|" + slot[1]);
        return !bad;
    }
    bool set(int s, std::string_view p) { return change(s, std::string(p)); }
    bool empty(int s) { return change(s, ""); }
};

TEST(DiskPassword, OneAlwaysOpensTheDisk) {
    using namespace fbx::xserver::diskops;
    for (int at : {0, 1}) {
        FakeDisk d;
        d.slot[at] = "old one!";
        EXPECT_EQ(changePassword(d, "not this", "new one!"), -EACCES);
        EXPECT_EQ(d.step, 0);
        EXPECT_EQ(changePassword(d, "old one!", "new one!"), 0);
        EXPECT_EQ(d.slot[1 - at], "new one!");
        EXPECT_EQ(d.slot[at], "");                                // (the old one opens nothing)
        EXPECT_EQ(changePassword(d, "new one!", "third one"), 0);  // (and back into the first)
        EXPECT_EQ(d.slot[at], "third one");
    }
    for (int fail = 0; fail < 2; ++fail) {
        FakeDisk d;
        d.slot[0] = "old one!";
        d.fail_at = fail;
        EXPECT_EQ(changePassword(d, "old one!", "new one!"), -EIO) << fail;
        EXPECT_EQ(d.slot[0], "old one!");
        EXPECT_EQ(d.slot[1], "");                                 // (nothing half done stays)
        for (const auto& o : d.opened_by) EXPECT_TRUE(o.find("old one!") != std::string::npos || o.find("new one!") != std::string::npos) << o;
    }
    FakeDisk d;                                                   // its write went wrong
    d.slot[0] = "old one!";
    d.fail_at = 0;
    d.half = true;
    EXPECT_EQ(changePassword(d, "old one!", "new one!"), -EIO);
    EXPECT_EQ(d.slot[0] + "|" + d.slot[1], "old one!|");
}

TEST(DiskPassword, ASpareOneStays) {
    using namespace fbx::xserver::diskops;
    FakeDisk d;
    d.slot[0] = "old one!";
    d.slot[1] = "in the safe";
    EXPECT_EQ(changePassword(d, "old one!", "new one!"), 0);
    EXPECT_EQ(d.slot[0], "new one!");
    EXPECT_EQ(d.slot[1], "in the safe");
    d.step = 0;
    d.fail_at = 0;
    d.half = true;
    EXPECT_EQ(changePassword(d, "new one!", "third one"), -EIO);
    EXPECT_EQ(d.slot[0], "new one!");                             // (put back)
    EXPECT_EQ(slotsUsed("Metadata on nda0p4:\n   version: 7\n     keys: 0x01\niterations: 1\n"), 1u);
    EXPECT_EQ(slotsUsed("     keys: 0x03\n"), 3u);
    EXPECT_EQ(slotsUsed("nothing"), 0u);
}
