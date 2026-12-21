// The Hands-Free Profile's audio gateway AT side (hfp_ag.h): a headset's service
// level connection as headsets do it, then its button, gains and battery.
#include "xserver/hfp_ag.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::hfp;

TEST(HfpAg, ServiceLevelConnection) {
    AudioGateway ag;
    // HF features: EC/NR, three-way, CLI, voice recognition, volume, enhanced status, codec negotiation.
    EXPECT_EQ(ag.feed("AT+BRSF=191\r"), "\r\n+BRSF: 4\r\n\r\nOK\r\n");
    EXPECT_EQ(ag.headsetFeatures(), 191u);
    EXPECT_TRUE(ag.headsetFeatures() & kHfVoiceRecognition);
    EXPECT_EQ(ag.feed("AT+BAC=1,2\r"), "\r\nOK\r\n");
    const std::string cind = ag.feed("AT+CIND=?\r");
    EXPECT_NE(cind.find("(\"battchg\",(0-5))"), std::string::npos);
    EXPECT_TRUE(cind.ends_with("\r\nOK\r\n"));
    EXPECT_EQ(ag.feed("AT+CIND?\r"), "\r\n+CIND: 1,0,0,0,5,0,5\r\n\r\nOK\r\n");
    EXPECT_FALSE(ag.connected());
    EXPECT_EQ(ag.feed("AT+CMER=3,0,0,1\r"), "\r\nOK\r\n");
    EXPECT_TRUE(ag.connected());
    auto ev = ag.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::Connected);
    // What headsets ask next: accepted.
    EXPECT_EQ(ag.feed("AT+CLIP=1\rAT+CCWA=1\rAT+NREC=0\rAT+CMEE=1\r"),
              "\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n\r\nOK\r\n");
    EXPECT_TRUE(ag.feed("AT+COPS?\r").starts_with("\r\n+COPS: 0,0,"));
    EXPECT_EQ(ag.feed("AT+XAPL=ABCD-1234-0100,10\r"), "\r\nOK\r\n");   // only OK: we don't say we're Apple's
    EXPECT_EQ(ag.feed("AT+FOO=1\r"), "\r\nERROR\r\n");
    EXPECT_TRUE(ag.takeEvents().empty());
}

TEST(HfpAg, ButtonGainsBattery) {
    AudioGateway ag;
    ag.feed("AT+BRSF=8\rAT+CIND=?\rAT+CIND?\rAT+CMER=3,0,0,1\r");
    (void)ag.takeEvents();
    // Split across reads, lower case: still one command.
    EXPECT_EQ(ag.feed("at+bv"), "");
    EXPECT_EQ(ag.feed("ra=1\r"), "\r\nOK\r\n");
    EXPECT_EQ(ag.feed("AT+VGS=12\rAT+VGM=20\r"), "\r\nOK\r\n\r\nOK\r\n");
    EXPECT_EQ(ag.feed("AT+IPHONEACCEV=2,1,7,2,0\r"), "\r\nOK\r\n");
    EXPECT_EQ(ag.feed("AT+BIEV=2,55\r"), "\r\nOK\r\n");
    EXPECT_EQ(ag.feed("AT+BVRA=0\r"), "\r\nOK\r\n");
    EXPECT_EQ(ag.feed("AT+BVRA=2\r"), "\r\nERROR\r\n");
    const auto ev = ag.takeEvents();
    ASSERT_EQ(ev.size(), 6u);
    EXPECT_EQ(ev[0].kind, Event::VoiceRecognition); EXPECT_EQ(ev[0].value, 1);
    EXPECT_EQ(ev[1].kind, Event::SpeakerGain);      EXPECT_EQ(ev[1].value, 12);
    EXPECT_EQ(ev[2].kind, Event::MicGain);          EXPECT_EQ(ev[2].value, 15);   // clamped
    EXPECT_EQ(ev[3].kind, Event::Battery);          EXPECT_EQ(ev[3].value, 80);   // 7 of 0-9
    EXPECT_EQ(ev[4].kind, Event::Battery);          EXPECT_EQ(ev[4].value, 55);
    EXPECT_EQ(ev[5].kind, Event::VoiceRecognition); EXPECT_EQ(ev[5].value, 0);
    EXPECT_EQ(ag.voiceRecognition(true), "\r\n+BVRA: 1\r\n");
    EXPECT_EQ(ag.speakerGain(99), "\r\n+VGS: 15\r\n");
}

TEST(HfpAg, Junk) {
    AudioGateway ag;
    EXPECT_EQ(ag.feed("\r\n\r\n"), "");
    EXPECT_EQ(ag.feed("hello\r"), "\r\nERROR\r\n");
    EXPECT_EQ(ag.feed("AT+BRSF=99999999999\r"), "\r\n+BRSF: 4\r\n\r\nOK\r\n");
    EXPECT_EQ(ag.headsetFeatures(), 0u);             // not a number it keeps
    EXPECT_EQ(ag.feed("AT+IPHONEACCEV=,,\r"), "\r\nOK\r\n");
    EXPECT_EQ(ag.feed(std::string(600, 'A')), "");   // no line end: dropped, not kept growing
    EXPECT_EQ(ag.feed("AT+CIND?\r"), "\r\n+CIND: 1,0,0,0,5,0,5\r\n\r\nOK\r\n");
    EXPECT_TRUE(ag.takeEvents().empty());
}

// The RFCOMM channel from a hands-free service's SDP protocol list: the QCY T13's
// (channel 4, the list's last bytes, which a loop one byte short missed: no microphone).
TEST(HfpAg, RfcommChannelFromSdp) {
    const uint8_t qcy[] = {0x36, 0x00, 0x0e, 0x36, 0x00, 0x03, 0x19, 0x01, 0x00,
                           0x36, 0x00, 0x05, 0x19, 0x00, 0x03, 0x08, 0x04};
    EXPECT_EQ(rfcommChannel(qcy, sizeof(qcy)), 4);
    EXPECT_EQ(rfcommChannel(qcy, sizeof(qcy) - 1), 0);    // cut short: no channel byte
    const uint8_t l2cap_only[] = {0x36, 0x00, 0x05, 0x36, 0x00, 0x03, 0x19, 0x01, 0x00};
    EXPECT_EQ(rfcommChannel(l2cap_only, sizeof(l2cap_only)), 0);
    EXPECT_EQ(rfcommChannel(nullptr, 0), 0);
}
