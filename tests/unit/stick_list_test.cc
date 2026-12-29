#include "xserver/stick_list.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::sticks;

namespace {

// (The computer's own disk as kern.geom.conftxt has it, with made-up sticks next to it.)
const char* const kOwn =
    "0 DISK nda0 256060514304 512 hd 0 sc 0\n"
    "1 PART nda0p4 253639000064 512 i 4 o 2421161984 ty freebsd-zfs xs GPT xt 516e7cba\n"
    "1 PART nda0p1 272629760 512 i 1 o 20480 ty efi xs GPT xt c12a7328\n"
    "2 LABEL gpt/efiboot0 272629760 512 i 0 o 0\n";

std::vector<Volume> with(const std::string& more, bool usb = true) { return volumes(kOwn + more, usb); }

TEST(StickList, TheNameOfWhatIsOnAPartition) {
    const std::string all = "0 DISK ada1 1000 512 hd 0 sc 0\n"
                            "1 PART ada1p1 400 512 i 1 o 40 ty ms-basic-data xs GPT xt x\n"
                            "2 LABEL gpt/Mine 400 512 i 0 o 0\n"
                            "2 LABEL msdosfs/MY%20FILES 400 512 i 0 o 0\n"
                            "1 PART ada1p2 400 512 i 2 o 440 ty freebsd-ufs xs GPT xt x\n"
                            "0 DISK da0 1000 512 hd 0 sc 0\n"
                            "1 LABEL ufs/stick 1000 512 i 0 o 0\n";
    EXPECT_EQ("MY FILES", nameOn(all, "ada1p1"));
    EXPECT_EQ("", nameOn(all, "ada1p2"));       // (not the next disk's)
    EXPECT_EQ("", nameOn(all, "ada1"));         // (not its partition's)
    EXPECT_EQ("stick", nameOn(all, "da0"));
    EXPECT_EQ("", nameOn(all, "da9"));
}

}  // namespace

TEST(StickList, HowBigAPartitionIs) {
    const char* all = "0 DISK da0 15518924800 512 hd 255 sc 63\n"
                      "1 PART da0s1 15517876224 512 i 1 o 1048576 ty fat32lba xs MBR xt 12\n"
                      "2 LABEL msdosfs/STICK 15517876224 512 i 0 o 0\n";
    EXPECT_EQ(15517876224u, sizeOn(all, "da0s1"));
    EXPECT_EQ(15518924800u, sizeOn(all, "da0"));
    EXPECT_EQ(0u, sizeOn(all, "da0s2"));
    EXPECT_EQ(0u, sizeOn(all, "msdosfs/STICK"));
    EXPECT_EQ(0u, sizeOn("1 PART da0s1 lots\n1 PART da0s1\n", "da0s1"));
    EXPECT_EQ(0u, sizeOn("", "da0s1"));
}

TEST(StickList, TheComputersOwnDisksArent) {
    EXPECT_TRUE(with("").empty());
    EXPECT_EQ("", nameOn("", "da0"));
    EXPECT_TRUE(volumes("", true).empty());
    EXPECT_TRUE(volumes("nonsense\n\n0 DISK\n0 DISK da0\n", true).empty());
}

TEST(StickList, OnePartWithItsName) {
    const auto v = with("0 DISK da0 15518924800 512 hd 255 sc 63\n"
                        "1 PART da0s1 15517876224 512 i 1 o 1048576 ty fat32lba xs MBR xt 12\n"
                        "2 LABEL msdosfs/HOLIDAY%202026 15517876224 512 i 0 o 0\n");
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].dev, "da0s1");
    EXPECT_EQ(v[0].disk, "da0");
    EXPECT_EQ(nameOf(v[0]), "HOLIDAY 2026");
    EXPECT_EQ(v[0].names, (std::vector<std::string>{"da0s1", "msdosfs/HOLIDAY%202026"}));
    EXPECT_FALSE(v[0].card);
}

// Listed by its serial number too, a stick isn't there twice.
TEST(StickList, TheDisksOwnLabelIsNoSecondOne) {
    const auto v = with("0 DISK da0 15518924800 512 hd 255 sc 63\n"
                        "1 LABEL diskid/DISK-4C53 15518924800 512 i 0 o 0\n"
                        "2 PART diskid/DISK-4C53s1 15517876224 512 i 1 o 1048576 ty fat32lba xs MBR xt 12\n"
                        "1 PART da0s1 15517876224 512 i 1 o 1048576 ty fat32lba xs MBR xt 12\n");
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].dev, "da0s1");
}

TEST(StickList, NoPartsAtAll) {
    const auto v = with("0 DISK da1 8004304896 512 hd 255 sc 63\n");
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v[0].dev, "da1");
    EXPECT_EQ(nameOf(v[0]), "8.0 GB USB stick");
}

TEST(StickList, APartsNumberIsNoName) {
    const auto v = with("0 DISK da0 32010928128 512 hd 255 sc 63\n"
                        "1 PART da0p1 209715200 512 i 1 o 20480 ty efi xs GPT xt c12a\n"
                        "1 PART da0p2 31800000000 512 i 2 o 209735680 ty ms-basic-data xs GPT xt ebd0\n"
                        "2 LABEL gpt/Basic%20data%20partition 31800000000 512 i 0 o 0\n"
                        "2 LABEL gptid/1234 31800000000 512 i 0 o 0\n");
    ASSERT_EQ(v.size(), 1u);                               // not the efi one
    EXPECT_EQ(v[0].dev, "da0p2");
    EXPECT_EQ(nameOf(v[0]), "32 GB USB stick");
}

TEST(StickList, AMemoryCard) {
    const auto v = with("0 DISK mmcsd0 63864569856 512 hd 0 sc 0\n"
                        "1 PART mmcsd0s1 63860375552 512 i 1 o 4194304 ty ntfs xs MBR xt 7\n"
                        "0 DISK mmcsd0boot0 4194304 512 hd 0 sc 0\n", false);
    ASSERT_EQ(v.size(), 1u);
    EXPECT_TRUE(v[0].card);
    EXPECT_EQ(nameOf(v[0]), "64 GB memory card");
}

TEST(StickList, ADiskThatIsntUsbOrThatTheSystemIsOn) {
    const std::string sas = "0 DISK da0 1000204886016 512 hd 255 sc 63\n1 PART da0p1 1000204800000 512 i 1 o 20480 ty ms-basic-data xs GPT xt e\n";
    EXPECT_TRUE(with(sas, false).empty());
    EXPECT_EQ(with(sas, true).size(), 1u);
    EXPECT_TRUE(with("0 DISK da0 64000000000 512 hd 255 sc 63\n"
                     "1 PART da0p1 1000000 512 i 1 o 20480 ty ms-basic-data xs GPT xt e\n"
                     "1 PART da0p2 63000000000 512 i 2 o 2000000 ty freebsd-zfs xs GPT xt 5\n").empty());
}

TEST(StickList, LabelsCantCarryControlCharacters) {
    EXPECT_EQ(labelText("A%0aB%1b"), "A B");
    EXPECT_EQ(labelText("100%"), "100%");
    EXPECT_EQ(labelText("%zz"), "%zz");
    EXPECT_EQ(labelText("%41"), "A");
}

TEST(StickList, WhichDeviceToSwitchOff) {
    EXPECT_EQ(addressOf("bus=0 hubaddr=1 port=3 devaddr=4 interface=0 ugen=ugen0.4"), "0.4");
    EXPECT_EQ(addressOf("bus=0 hubaddr=1"), "");
    EXPECT_EQ(addressOf("ugen=ugen0.4;reboot"), "");
    EXPECT_EQ(serialOf("vendor=0x0781 product=0x5581 sernum=\"4C5300\" release=0x0100"), "4C5300");
    EXPECT_EQ(serialOf("vendor=0x0781"), "");
    const Device a{"0.4", "AAA"}, b{"0.5", "BBB"}, c{"0.6", "BBB"};
    EXPECT_EQ(deviceOf({a, b}, "BBB", 2), "0.5");
    EXPECT_EQ(deviceOf({a, b, c}, "BBB", 3), "");          // two alike: not a guess
    EXPECT_EQ(deviceOf({a}, "", 1), "0.4");
    EXPECT_EQ(deviceOf({a}, "", 2), "");
    EXPECT_EQ(deviceOf({a, b}, "CCC", 2), "");
}

TEST(StickList, APartitionByItsLabel) {
    const char* all = "0 DISK nda0 256060514304 512 hd 0 sc 0\n"
                      "1 PART nda0p2 524288 512 i 2 o 272650240 ty freebsd-boot xs GPT xt x\n"
                      "2 LABEL gpt/gptboot0 524288 512 i 0 o 0\n"
                      "1 PART nda0p1 272629760 512 i 1 o 20480 ty efi xs GPT xt x\n"
                      "2 LABEL gpt/efiboot0 272629760 512 i 0 o 0\n"
                      "0 DISK da0 1000 512 hd 0 sc 0\n"
                      "1 LABEL msdosfs/STICK 1000 512 i 0 o 0\n";
    EXPECT_EQ(deviceOfLabel(all, "gpt/efiboot0"), "nda0p1");
    EXPECT_EQ(deviceOfLabel(all, "gpt/gptboot0"), "nda0p2");
    EXPECT_EQ(deviceOfLabel(all, "msdosfs/STICK"), "da0") << "a disk used whole";
    EXPECT_EQ(deviceOfLabel(all, "nda0p1"), "nda0p1");
    EXPECT_EQ(deviceOfLabel(all, "gpt/elsewhere"), "gpt/elsewhere");
    EXPECT_EQ(deviceOfLabel("", "da0"), "da0");
}
