// The Wi-Fi signal from `ifconfig wlanN list sta` (include/xserver/wifi_signal.h).
#include "xserver/wifi_signal.h"
#include <gtest/gtest.h>

using fbx::xserver::wifi::signalDbm;

static const std::string kHead = "ADDR               AID CHAN RATE RSSI IDLE  TXSEQ  RXSEQ CAPS FLAG        \n";

TEST(WifiSignal, ReadsTheAccessPoint) {
    EXPECT_EQ(signalDbm(kHead + "00:11:22:33:44:55    2  149  54M 43.5    0   3559  33040 EP   AQU  HTCAP RSN WME\n"), -53);
    EXPECT_EQ(signalDbm(kHead + "00:11:22:33:44:55    2    6  54M 16.0    0   3559  33040 EP   AQU\n"), -80);
}

TEST(WifiSignal, UnknownIsZero) {
    EXPECT_EQ(signalDbm(""), 0);
    EXPECT_EQ(signalDbm(kHead), 0);                                   // not associated
    EXPECT_EQ(signalDbm(kHead + "00:11:22:33:44:55 2 149\n"), 0);     // cut short
    EXPECT_EQ(signalDbm(kHead + "00:11:22:33:44:55 2 149 54M x 0\n"), 0);
    EXPECT_EQ(signalDbm(kHead + "00:11:22:33:44:55 2 149 54M 0.0 0\n"), 0);
    EXPECT_EQ(signalDbm("ifconfig: interface wlan0 does not exist\n"), 0);
}
