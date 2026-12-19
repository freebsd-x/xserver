// Phones and cameras on USB (usb_media.h): told apart from what usbconfig prints of them
// (the format of usr.sbin/usbconfig/dump.c), named, and opened with the right program.
#include "xserver/usb_media.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::usbmedia;

namespace {

// One interface, as `usbconfig dump_curr_config_desc` prints it.
std::string iface(int n, int cls, int sub, int proto, const char* name) {
    char b[512];
    std::snprintf(b, sizeof(b),
                  "\n    Interface %d\n"
                  "      bLength = 0x0009 \n"
                  "      bDescriptorType = 0x0004 \n"
                  "      bInterfaceNumber = 0x%04x \n"
                  "      bAlternateSetting = 0x0000 \n"
                  "      bNumEndpoints = 0x0003 \n"
                  "      bInterfaceClass = 0x%04x  <%s>\n"
                  "      bInterfaceSubClass = 0x%04x \n"
                  "      bInterfaceProtocol = 0x%04x \n"
                  "      iInterface = 0x%04x  <%s>\n",
                  n, n, cls, cls == 6 ? "Still imaging" : cls == 8 ? "Mass storage" : "Vendor specific",
                  sub, proto, name ? 5 : 0, name ? name : "no string");
    return b;
}
const std::string kHead =
    "ugen1.8: <Google Pixel 8> at usbus1, cfg=0 md=HOST spd=HIGH (480Mbps) pwr=ON (500mA)\n\n"
    "\n  Configuration index 0\n\n    bLength = 0x0009 \n    bDescriptorType = 0x0002 \n";

}  // namespace

TEST(UsbMedia, AnAndroidPhoneSaysMtpOnAVendorInterface) {
    EXPECT_EQ(kindOf(kHead + iface(0, 0xff, 0xff, 0x00, "MTP")), Kind::Phone);
    // With USB debugging on: the MTP interface, and adb's beside it.
    EXPECT_EQ(kindOf(kHead + iface(0, 0xff, 0xff, 0x00, "MTP") + iface(1, 0xff, 0x42, 0x01, "ADB Interface")), Kind::Phone);
}

TEST(UsbMedia, APhoneOnAStillImageInterfaceThatSaysMtpIsAPhone) {
    EXPECT_EQ(kindOf(kHead + iface(0, 0x06, 0x01, 0x01, "MTP")), Kind::Phone);
}

TEST(UsbMedia, AStillImageInterfaceIsACamera) {
    EXPECT_EQ(kindOf(kHead + iface(0, 0x06, 0x01, 0x01, nullptr)), Kind::Camera);
    EXPECT_EQ(kindOf(kHead + iface(0, 0x06, 0x01, 0x01, "PTP")), Kind::Camera);
}

TEST(UsbMedia, AnythingElseIsNeither) {
    EXPECT_EQ(kindOf(kHead + iface(0, 0x08, 0x06, 0x50, nullptr)), Kind::None);   // a stick
    EXPECT_EQ(kindOf(kHead + iface(0, 0xff, 0x42, 0x01, "ADB Interface")), Kind::None);
    EXPECT_EQ(kindOf(kHead + iface(0, 0x06, 0x02, 0x01, nullptr)), Kind::None);   // still imaging, not PTP
    // (The subclass of one interface isn't the class of the next.)
    EXPECT_EQ(kindOf(kHead + iface(0, 0x06, 0x00, 0x00, nullptr) + iface(1, 0x08, 0x01, 0x50, nullptr)), Kind::None);
    EXPECT_EQ(kindOf(""), Kind::None);
    EXPECT_EQ(kindOf("No device match or lack of permissions.\n"), Kind::None);
}

TEST(UsbMedia, NamesComeFromTheDeviceDescriptor) {
    const std::string d =
        "ugen1.8: <Google Pixel 8> at usbus1, cfg=0 md=HOST spd=HIGH (480Mbps) pwr=ON (500mA)\n\n"
        "  bLength = 0x0012 \n  idVendor = 0x18d1 \n  idProduct = 0x4ee1 \n"
        "  iManufacturer = 0x0001  <Google>\n  iProduct = 0x0002  <Pixel 8>\n  iSerialNumber = 0x0003  <3A0B1C>\n";
    const Names n = namesOf(d);
    EXPECT_EQ(n.product, "Pixel 8");
    EXPECT_EQ(n.maker, "Google");
    EXPECT_EQ(nameOf(n, Kind::Phone), "Pixel 8");
    EXPECT_EQ(nameOf(namesOf("  iManufacturer = 0x0001  <Canon Inc.>\n  iProduct = 0x0000  <no string>\n"), Kind::Camera), "Canon Inc. camera");
    EXPECT_EQ(nameOf(namesOf("  iProduct = 0x0002  <retrieving string failed>\n"), Kind::Phone), "Phone");
    EXPECT_EQ(nameOf(Names{}, Kind::Camera), "Camera");
}

TEST(UsbMedia, AFolderIsOneSafeComponent) {
    EXPECT_EQ(folderOf("Pixel 8"), "Pixel 8");
    EXPECT_EQ(folderOf("../../etc"), "etc");                  // (nothing to climb out with)
    EXPECT_EQ(folderOf("a/b"), "a b");
    EXPECT_EQ(folderOf(".hidden"), "hidden");
    EXPECT_EQ(folderOf("   "), "");
    EXPECT_EQ(folderOf(std::string(100, 'x')).size(), 60u);
    for (const char* bad : {"", ".", "..", ".x", "a/b", " x", "a\nb"}) EXPECT_FALSE(safeFolder(bad)) << bad;
    for (const char* good : {"Pixel 8", "Canon Inc. camera", "Phone 2"}) EXPECT_TRUE(safeFolder(good)) << good;
}

TEST(UsbMedia, AddressesAreTwoSmallNumbers) {
    uint32_t b = 0, a = 0;
    EXPECT_TRUE(parseAddress("1.8", b, a));
    EXPECT_EQ(b, 1u);
    EXPECT_EQ(a, 8u);
    for (const char* bad : {"", "1", "1.", ".8", "1.8.0", "1.0", "1.200", "-1.8", "1.8 ", "x.8", "1234.5", "1.8/../.."})
        EXPECT_FALSE(parseAddress(bad, b, a)) << bad;
}

TEST(UsbMedia, OnlyDevicesNoDriverHasAreLookedAt) {
    const std::string devinfo =
        "  uhub4 <hub> pnpinfo vendor=0x0424 at bus=1 hubaddr=1 port=1 devaddr=2 interface=0 ugen=ugen1.2\n"
        "  umass0 <Card Reader> pnpinfo vendor=0x05ac at bus=3 hubaddr=2 port=1 devaddr=3 interface=0 ugen=ugen3.3\n"
        "  ums0 <Mouse> pnpinfo at bus=1 devaddr=10 interface=0 ugen=ugen1.10\n";
    EXPECT_EQ(unclaimed({"ugen0.1", "ugen1.1", "ugen1.2", "ugen1.8", "ugen3.3", "ugen1.1x", "ugen1.10", "ugen1.1"}, devinfo),
              (std::vector<std::string>{"1.8"}));   // (1.10's driver isn't 1.1's; X.1: root hubs)
}
