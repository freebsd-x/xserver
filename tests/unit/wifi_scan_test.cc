// The networks a scan found (include/xserver/wifi_scan.h).
#include "xserver/wifi_scan.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::wifi;

TEST(WifiScan, NamesWithSpacesAndOtherLetters) {
    const auto nets = scanResults("bssid / frequency / signal level / flags / ssid\n"
                                  "00:11:22:33:44:55\t2437\t-52\t[WPA2-PSK-CCMP][ESS]\tMy Home Network\n"
                                  "00:11:22:33:44:56\t5180\t-60\t[WPA2-PSK+SAE-CCMP][ESS]\t\\xec\\x9a\\xb0\\xeb\\xa6\\xac \\xec\\xa7\\x91\n"
                                  "00:11:22:33:44:57\t5180\t-70\t[ESS]\ta\\\"b\\\\c \n"
                                  "00:11:22:33:44:58\t5180\t-71\t[WPA-PSK-TKIP][ESS]\told\n");
    ASSERT_EQ(nets.size(), 4u);
    EXPECT_STREQ(nets[0].ssid_, "My Home Network");
    EXPECT_STREQ(nets[0].bssid_, "00:11:22:33:44:55");
    EXPECT_EQ(nets[0].signal_strength_, -52);
    EXPECT_EQ(nets[0].security_type_, 1u);
    EXPECT_STREQ(nets[1].ssid_, "우리 집");
    EXPECT_EQ(nets[1].security_type_, 2u);
    EXPECT_STREQ(nets[2].ssid_, "a\"b\\c ");             // (a space at the end is the name's too)
    EXPECT_EQ(nets[2].is_secure_, 0u);
    EXPECT_EQ(nets[3].is_secure_, 1u);                    // the first WPA asks for a password as well
}

TEST(WifiScan, HiddenOnesAndHalfLinesAreLeftOut) {
    EXPECT_TRUE(scanResults("").empty());
    EXPECT_TRUE(scanResults("bssid / frequency / signal level / flags / ssid\n00:11:22:33:44:55\t2437\t-52\t[ESS]\t\n"
                            "00:11:22:33:44:55\t2437\t-52\t[ESS]\t\\x00\\x00\\x00\n00:11:22:33:44:55\t2437\n").empty());
}

TEST(WifiScan, FromIfconfig) {
    const auto nets = ifconfigScan("SSID/MESH ID                      BSSID              CHAN RATE    S:N     INT CAPS\n"
                                   "My Home Network                   00:11:22:33:44:55    6   54M  -52:-96   100 EP   RSN WME\n"
                                   "cafe                              00:11:22:33:44:56   36   54M  -70:-96   100 E    WME\n"
                                   "                                  00:11:22:33:44:57   36   54M  -70:-96   100 EP   RSN\n");
    ASSERT_EQ(nets.size(), 2u);
    EXPECT_STREQ(nets[0].ssid_, "My Home Network");
    EXPECT_EQ(nets[0].signal_strength_, -52);
    EXPECT_EQ(nets[0].is_secure_, 1u);
    EXPECT_STREQ(nets[1].ssid_, "cafe");
    EXPECT_EQ(nets[1].is_secure_, 0u);
}
