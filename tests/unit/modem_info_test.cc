// SPDX-License-Identifier: MIT
// What a modem says, read (xserver/modem_info.h): MBIM's status, AT replies, and which
// network cards are modems; and the root requests checked (xserver/modem_ops.h).
#include "xserver/modem_info.h"
#include "xserver/modem_ops.h"

#include <gtest/gtest.h>

#include <cstring>

namespace m = fbx::xserver::modem;

namespace {

void put(uint16_t* to, size_t n, const char16_t* s) {
    for (size_t i = 0; i < n && s[i]; ++i) to[i] = static_cast<uint16_t>(s[i]);
}

m::UmbInfo umb() {
    m::UmbInfo u;
    std::memset(&u, 0, sizeof(u));
    u.rssi = m::kUnknown;
    return u;
}

}  // namespace

TEST(ModemBars, FromTheStrength) {
    EXPECT_EQ(m::bars(-70), 4);
    EXPECT_EQ(m::bars(-85), 4);
    EXPECT_EQ(m::bars(-90), 3);
    EXPECT_EQ(m::bars(-100), 2);
    EXPECT_EQ(m::bars(-110), 1);
    EXPECT_EQ(m::bars(-113), 0);
    EXPECT_EQ(m::bars(m::kUnknown), -1);
    EXPECT_EQ(m::bars(5), -1);                           // (nonsense from a modem: unknown)
}

TEST(ModemMbim, ConnectedOnLte) {
    auto u = umb();
    u.state = 7;                                         // up
    u.sim_state = 1;                                     // initialized
    u.pin_state = 1;                                     // unlocked
    u.regstate = 3;                                      // home
    u.cellclass = 0x20;                                  // LTE
    u.rssi = -77;
    u.enable_roaming = 0;
    u.downlink_speed = 150000000;
    put(u.provider, 20, u"SK Telecom");
    const auto s = m::fromUmb(u);
    EXPECT_EQ(s.kind, m::Kind::Mbim);
    EXPECT_EQ(s.sim, m::Sim::Ready);
    EXPECT_EQ(s.reg, m::Reg::Home);
    EXPECT_EQ(s.tech, m::Tech::G4);
    EXPECT_STREQ(m::techName(s.tech), "LTE");
    EXPECT_EQ(s.provider, "SK Telecom");
    EXPECT_EQ(m::bars(s.dbm), 4);
    EXPECT_TRUE(s.connected);
    EXPECT_FALSE(s.roaming_allowed);
    EXPECT_EQ(s.down_bps, 150000000u);
    EXPECT_EQ(s.pin_tries, -1);
}

TEST(ModemMbim, TheSimAsksForItsPin) {
    auto u = umb();
    u.state = 3;                                         // radio on
    u.sim_state = 6;                                     // locked
    u.pin_state = 0;
    u.pin_attempts_left = 3;
    auto s = m::fromUmb(u);
    EXPECT_EQ(s.sim, m::Sim::PinNeeded);
    EXPECT_EQ(s.pin_tries, 3);
    EXPECT_FALSE(s.connected);
    u.pin_state = 2;
    u.pin_attempts_left = 10;
    s = m::fromUmb(u);
    EXPECT_EQ(s.sim, m::Sim::PukNeeded);
    EXPECT_EQ(s.pin_tries, 10);
}

TEST(ModemMbim, NoSimAndABadOne) {
    auto u = umb();
    u.sim_state = 2;
    EXPECT_EQ(m::fromUmb(u).sim, m::Sim::None);
    u.sim_state = 3;
    EXPECT_EQ(m::fromUmb(u).sim, m::Sim::Failed);
    u.sim_state = 0;
    EXPECT_EQ(m::fromUmb(u).sim, m::Sim::Unknown);
}

TEST(ModemMbim, RoamingAndTheOlderNetworks) {
    auto u = umb();
    u.regstate = 4;
    u.enable_roaming = 1;
    u.cellclass = 0x08 | 0x10;                           // HSPA
    auto s = m::fromUmb(u);
    EXPECT_EQ(s.reg, m::Reg::Roaming);
    EXPECT_TRUE(s.roaming_allowed);
    EXPECT_EQ(s.tech, m::Tech::G3);
    u.cellclass = 0x02;                                  // EDGE
    EXPECT_EQ(m::fromUmb(u).tech, m::Tech::G2);
    u.regstate = 6;
    EXPECT_EQ(m::fromUmb(u).reg, m::Reg::Denied);
}

TEST(ModemMbim, ANameInAnyScriptAndNoControlCharacters) {
    auto u = umb();
    put(u.provider, 20, u"KT \U0001F4F6\n올레");           // (a pair of surrogates, a newline)
    EXPECT_EQ(m::fromUmb(u).provider, "KT \xF0\x9F\x93\xB6올레");
    auto full = umb();
    for (auto& c : full.provider) c = 'A';               // (all 20 used: no 0 at the end)
    EXPECT_EQ(m::fromUmb(full).provider, std::string(20, 'A'));
    auto lone = umb();
    lone.provider[0] = 0xD800;                           // (half a pair)
    lone.provider[1] = 'x';
    EXPECT_EQ(m::fromUmb(lone).provider, "\xEF\xBF\xBDx");
}

TEST(ModemAt, TheSim) {
    EXPECT_EQ(m::at::sim("\r\n+CPIN: READY\r\n\r\nOK\r\n"), m::Sim::Ready);
    EXPECT_EQ(m::at::sim("+CPIN: SIM PIN\r\nOK\r\n"), m::Sim::PinNeeded);
    EXPECT_EQ(m::at::sim("+CPIN: SIM PUK\r\nOK\r\n"), m::Sim::PukNeeded);
    EXPECT_EQ(m::at::sim("\r\n+CME ERROR: 10\r\n"), m::Sim::None);
    EXPECT_EQ(m::at::sim("\r\n+CME ERROR: SIM not inserted\r\n"), m::Sim::None);
    EXPECT_EQ(m::at::sim("\r\nERROR\r\n"), m::Sim::Unknown);
    EXPECT_EQ(m::at::sim(""), m::Sim::Unknown);
    EXPECT_EQ(m::at::sim("+CPIN: SIM PIN2\r\nOK\r\n"), m::Sim::Ready);
    EXPECT_EQ(m::at::sim("+CPIN: SIM PUK2\r\nOK\r\n"), m::Sim::Ready);
}

TEST(ModemAt, TheSignal) {
    EXPECT_EQ(m::at::dbm("\r\n+CSQ: 17,99\r\n\r\nOK\r\n"), -79);
    EXPECT_EQ(m::at::dbm("+CSQ: 0,0\r\nOK"), -113);
    EXPECT_EQ(m::at::dbm("+CSQ: 31,0\r\nOK"), -51);
    EXPECT_EQ(m::at::dbm("+CSQ: 99,99\r\nOK"), m::kUnknown);
    EXPECT_EQ(m::at::dbm("+CSQ: x\r\nOK"), m::kUnknown);
    EXPECT_EQ(m::at::dbm("OK"), m::kUnknown);
}

TEST(ModemAt, TheNetworksName) {
    m::Status s;
    m::at::operatorOf("\r\n+COPS: 0,0,\"LG U+\",7\r\n\r\nOK\r\n", s);
    EXPECT_EQ(s.provider, "LG U+");
    EXPECT_EQ(s.tech, m::Tech::G4);
    m::Status t;
    m::at::operatorOf("+COPS: 0,0,\"Vodafone\",2\r\nOK", t);
    EXPECT_EQ(t.provider, "Vodafone");
    EXPECT_EQ(t.tech, m::Tech::G3);
    m::Status g;
    m::at::operatorOf("+COPS: 0,0,\"O2\",0\r\nOK", g);
    EXPECT_EQ(g.tech, m::Tech::G2);
    m::Status none;
    m::at::operatorOf("+COPS: 0\r\nOK", none);           // (not registered)
    EXPECT_EQ(none.provider, "");
    m::Status open;
    m::at::operatorOf("+COPS: 0,0,\"unended\r\nOK", open);
    EXPECT_EQ(open.provider, "");
}

TEST(ModemAt, Registration) {
    EXPECT_EQ(m::at::reg("+CREG: 0,1\r\nOK"), m::Reg::Home);
    EXPECT_EQ(m::at::reg("+CREG: 2,5,\"1A2B\",\"01C3D4E5\",7\r\nOK"), m::Reg::Roaming);
    EXPECT_EQ(m::at::reg("+CREG: 0,2\r\nOK"), m::Reg::Searching);
    EXPECT_EQ(m::at::reg("+CREG: 0,3\r\nOK"), m::Reg::Denied);
    EXPECT_EQ(m::at::reg("+CREG: 1\r\nOK"), m::Reg::Home);   // (the stat alone)
    EXPECT_EQ(m::at::reg("ERROR"), m::Reg::Unknown);
}

TEST(ModemAt, OkAndErrors) {
    EXPECT_TRUE(m::at::ok("AT\r\r\nOK\r\n"));
    EXPECT_FALSE(m::at::ok("\r\nERROR\r\n"));
    EXPECT_FALSE(m::at::ok("\r\n+CME ERROR: 16\r\n"));
    EXPECT_FALSE(m::at::ok(""));
    EXPECT_FALSE(m::at::ok("+CSQ: 10,99\r\nNOK"));        // (a word that only ends in OK)
}

TEST(ModemNetworkCard, PhonesAndModemMakersOnly) {
    EXPECT_TRUE(m::networkCardIsModem("ipheth", ""));     // an iPhone sharing its connection
    EXPECT_TRUE(m::networkCardIsModem("urndis", "vendor=0x18d1 product=0x4ee3"));   // Android's
    EXPECT_TRUE(m::networkCardIsModem("cdce", "vendor=0x12d1 product=0x14dc devclass=0x02"));   // Huawei HiLink
    EXPECT_TRUE(m::networkCardIsModem("cdce", "vendor=0x19D2 product=0x1405"));     // ZTE
    EXPECT_FALSE(m::networkCardIsModem("cdce", "vendor=0x0bda product=0x8153"));    // a Realtek adapter
    EXPECT_FALSE(m::networkCardIsModem("cdce", "product=0x14dc"));
    EXPECT_FALSE(m::networkCardIsModem("cdce", "vendor=0x12"));
    EXPECT_FALSE(m::networkCardIsModem("ure", "vendor=0x12d1"));                    // (not a modem's driver)
    EXPECT_EQ(m::vendorOf("vendor=0x2c7c product=0x0125"), 0x2c7c);
}

TEST(ModemMbim, TheApnsPasswordIsForgotten) {
    auto u = umb();
    put(u.username, 205, u"mobile");
    put(u.password, 205, u"secret");
    u.usernamelen = u.passwordlen = 12;
    m::forget(u);
    for (auto c : u.username) EXPECT_EQ(c, 0);
    for (auto c : u.password) EXPECT_EQ(c, 0);
    EXPECT_EQ(u.passwordlen, 0);
}

namespace mo = fbx::xserver::modemops;

TEST(ModemOps, OnlyAModemsInterface) {
    EXPECT_TRUE(mo::interfaceOk("umb0"));
    EXPECT_TRUE(mo::interfaceOk("ue12"));
    EXPECT_FALSE(mo::interfaceOk("umb"));
    EXPECT_FALSE(mo::interfaceOk("em0"));
    EXPECT_FALSE(mo::interfaceOk("wlan0"));
    EXPECT_FALSE(mo::interfaceOk("umb0;reboot"));
    EXPECT_FALSE(mo::interfaceOk("umb1234"));
    EXPECT_FALSE(mo::interfaceOk("../umb0"));
}

TEST(ModemOps, ThePin) {
    auto p = mo::readPin("umb0\n1234");
    ASSERT_TRUE(p);
    EXPECT_EQ(mo::umbctlPin(*p), "pin=1234\n");
    EXPECT_TRUE(mo::readPin("umb0\n12345678"));
    EXPECT_FALSE(mo::readPin("umb0\n123"));
    EXPECT_FALSE(mo::readPin("umb0\n123456789"));
    EXPECT_FALSE(mo::readPin("umb0\n12a4"));
    EXPECT_FALSE(mo::readPin("ue0\n1234"));                 // (a network card has no SIM of ours)
    EXPECT_FALSE(mo::readPin("umb0\n1234\nextra"));
    EXPECT_FALSE(mo::readPin("umb0"));
}

TEST(ModemOps, ConnectingAnMbimModem) {
    auto c = mo::readConnect("umb0\nlte.example.com\n\n\n0");
    ASSERT_TRUE(c);
    EXPECT_EQ(mo::umbctlConnect(*c), "apn=lte.example.com\n-roaming\n");
    c = mo::readConnect("umb1\ninternet\nmobile\nweb-pass\n1");
    ASSERT_TRUE(c);
    EXPECT_EQ(mo::umbctlConnect(*c), "apn=internet\nusername=mobile\npassword=web-pass\nroaming\n");
    EXPECT_TRUE(mo::readConnect("umb0\n\n\n\n0"));          // (some providers want none)
    EXPECT_FALSE(mo::readConnect("umb0\nbad apn\n\n\n0"));
    EXPECT_FALSE(mo::readConnect("umb0\ninternet\nuser\npass#word\n0"));   // (# is umbctl's comment)
    EXPECT_FALSE(mo::readConnect("umb0\ninternet\n\n\n2"));
    EXPECT_FALSE(mo::readConnect("umb0\ninternet\n\n\n"));
    EXPECT_FALSE(mo::readConnect("umb0\ninternet\n\n0"));
    EXPECT_FALSE(mo::readConnect(std::string("umb0\n") + std::string(64, 'a') + "\n\n\n0"));
}

TEST(ModemOps, ConnectingANetworkCardTakesNoApn) {
    EXPECT_TRUE(mo::readConnect("ue0\n\n\n\n0"));
    EXPECT_FALSE(mo::readConnect("ue0\ninternet\n\n\n0"));
    EXPECT_FALSE(mo::readConnect("ue0\n\nuser\n\n0"));
    EXPECT_TRUE(mo::disconnectOk("ue0"));
    EXPECT_FALSE(mo::disconnectOk("ue0\n"));
}

TEST(ModemOps, TheDnsServersGiven) {
    uint32_t dns[2] = {0, 0};
    EXPECT_EQ(mo::resolvConf(dns, 2), "");
    const unsigned char a[4] = {168, 126, 63, 1}, b[4] = {8, 8, 4, 4};
    std::memcpy(&dns[0], a, 4);
    std::memcpy(&dns[1], b, 4);
    EXPECT_EQ(mo::resolvConf(dns, 2), "nameserver 168.126.63.1\nnameserver 8.8.4.4\n");
}

TEST(ModemInfo, AnAnswerIsWholeAtItsLinesEnd) {
    EXPECT_FALSE(m::at::ended(""));
    EXPECT_FALSE(m::at::ended("\r\n+CME ERROR: 1"));        // (a 10, with the 0 still to come)
    EXPECT_TRUE(m::at::ended("\r\n+CME ERROR: 10\r\n"));
    EXPECT_FALSE(m::at::ended("AT\r\r\nO"));
    EXPECT_FALSE(m::at::ended("+CSQ: 20,99\r\n\r\nOK"));
    EXPECT_TRUE(m::at::ended("+CSQ: 20,99\r\n\r\nOK\r"));
}

TEST(ModemInfo, OnLteAlone) {
    EXPECT_EQ(m::at::reg("+CEREG: 0,1\r\nOK\r\n", "+CEREG:"), m::Reg::Home);
    EXPECT_EQ(m::at::reg("+CEREG: 0,1\r\nOK\r\n"), m::Reg::Unknown);
    m::Status s;
    m::at::operatorOf("+COPS: 0,0,\"KT\",13\r\nOK\r\n", s);
    EXPECT_EQ(s.tech, m::Tech::G4);
}

TEST(ModemInfo, WhatTheSimMadeOfAPin) {
    using S = m::Sim;
    using P = m::PinSaid;
    EXPECT_EQ(m::pinSaid(3, S::Ready, -1), P::Right);
    EXPECT_EQ(m::pinSaid(3, S::PinNeeded, 3), P::Nothing);
    EXPECT_EQ(m::pinSaid(3, S::PinNeeded, 2), P::Wrong);
    EXPECT_EQ(m::pinSaid(1, S::PukNeeded, 10), P::Wrong);
    EXPECT_EQ(m::pinSaid(-1, S::PinNeeded, 2), P::Nothing);   // (not known before: no telling)
    EXPECT_EQ(m::pinSaid(3, S::Unknown, -1), P::Nothing);
    EXPECT_EQ(m::pinSaid(3, S::None, -1), P::Failed);
}
