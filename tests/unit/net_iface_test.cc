// Which adapter the computer is online with.

#include "xserver/net_iface.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::netiface;

TEST(NetIface, AnyWiredAdapter) {
    for (const char* n : {"em0", "ue0", "igc0", "ix1", "rge0", "vtnet0", "alc0"})
        EXPECT_EQ(online({{"lo0", true, true, true, true}, {n, true, true}}, ""), n);
}

TEST(NetIface, WifiFirstUnlessItsLeft) {
    const std::vector<Iface> both{{"ue0", true, true}, {"wlan0", true, true}};
    EXPECT_EQ(online(both, ""), "wlan0");
    EXPECT_EQ(online(both, "wlan0"), "ue0");
}

TEST(NetIface, NotThoseThatLeadNowhere) {
    EXPECT_EQ(online({}, ""), "");
    EXPECT_EQ(online({{"lo0", true, true, true, true}, {"tun0", true, true, true, true}}, ""), "");
    EXPECT_EQ(online({{"bridge0", true, true}, {"tap0", true, true}, {"wg0", true, true}, {"tailscale0", true, true}}, ""), "");
    EXPECT_EQ(online({{"em0", true, true, false}}, ""), "") << "its cable is out";
    EXPECT_EQ(online({{"em0", false, true}, {"em1", true, false}}, ""), "");
}
