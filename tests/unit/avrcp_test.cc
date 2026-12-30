#include "xserver/avrcp.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::avrcp;

namespace {

Packet bytes(std::initializer_list<int> b) {
    Packet p;
    for (int x : b) p.push_back(static_cast<uint8_t>(x));
    return p;
}

// Its answer to our GetCapabilities (label 0): the events it has.
Packet capabilities(std::initializer_list<int> events) {
    Packet p = bytes({0x02, 0x11, 0x0E, kStable, kPanel, 0x00, 0x00, 0x19, 0x58, kGetCapabilities, 0x00,
                      0x00, static_cast<int>(2 + events.size()), kEventsSupported, static_cast<int>(events.size())});
    for (int e : events) p.push_back(static_cast<uint8_t>(e));
    return p;
}

Packet volumeNotice(int label, uint8_t response, int volume) {
    return bytes({label << 4 | 2, 0x11, 0x0E, response, kPanel, 0x00, 0x00, 0x19, 0x58,
                  kRegisterNotification, 0x00, 0x00, 0x02, kEventVolumeChanged, volume});
}

Packet key(int label, uint8_t op, bool released) {
    return bytes({label << 4, 0x11, 0x0E, kControl, kPanel, kPassThrough, (released ? 0x80 : 0) | op, 0x00});
}

}  // namespace

TEST(Avrcp, StartsByAskingWhichEventsItHas) {
    Remote r;
    EXPECT_EQ(r.start(), bytes({0x00, 0x11, 0x0E, kStatus, kPanel, 0x00, 0x00, 0x19, 0x58,
                                kGetCapabilities, 0x00, 0x00, 0x01, kEventsSupported}));
}

Packet accepted(int label, int volume) {
    return bytes({label << 4 | 2, 0x11, 0x0E, kAccepted, kPanel, 0x00, 0x00, 0x19, 0x58,
                  kSetAbsoluteVolume, 0x00, 0x00, 0x01, volume});
}

// Our 40% sent with its capabilities, and taken: it sets its own volume from then.
void takesOurs(Remote& r, int took = 51) {
    (void)r.setVolume(40);
    (void)r.start();
    (void)r.feed(capabilities({kEventVolumeChanged}));
    (void)r.feed(accepted(2, took));
    (void)r.takeEvents();
}

TEST(Avrcp, AHeadsetWithAbsoluteVolumeIsFollowedAndSet) {
    Remote r;
    EXPECT_TRUE(r.setVolume(40).empty());             // (kept: nothing to send it to yet)
    (void)r.start();
    auto out = r.feed(capabilities({0x01, 0x02, kEventVolumeChanged}));
    ASSERT_EQ(out.size(), 2u);
    // Registered for its volume (label 1), with its playback interval 0; and ours, 40%
    // as 51 of 127 (label 2).
    EXPECT_EQ(out[0], bytes({0x10, 0x11, 0x0E, kNotify, kPanel, 0x00, 0x00, 0x19, 0x58,
                             kRegisterNotification, 0x00, 0x00, 0x05, kEventVolumeChanged, 0, 0, 0, 0}));
    EXPECT_EQ(out[1], bytes({0x20, 0x11, 0x0E, kControl, kPanel, 0x00, 0x00, 0x19, 0x58,
                             kSetAbsoluteVolume, 0x00, 0x00, 0x01, 51}));
    EXPECT_TRUE(r.takeEvents().empty());
    EXPECT_FALSE(r.absoluteVolume());

    // Its own volume before it took ours: not followed.
    EXPECT_TRUE(r.feed(volumeNotice(1, kInterim, 100)).empty());
    EXPECT_TRUE(r.takeEvents().empty());
    // It took ours: it sets its own from now.
    EXPECT_TRUE(r.feed(accepted(2, 51)).empty());
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::AbsoluteVolume);
    EXPECT_EQ(ev[0].value, 1);
    EXPECT_TRUE(r.absoluteVolume());

    // Changed by its buttons: said, and asked again.
    out = r.feed(volumeNotice(1, kChanged, 127));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0][0], 0x30);                     // a new label
    EXPECT_EQ(out[0][9], kRegisterNotification);
    ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::Volume);
    EXPECT_EQ(ev[0].value, 100);

    // Ours to it again.
    out = r.setVolume(40);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], bytes({0x40, 0x11, 0x0E, kControl, kPanel, 0x00, 0x00, 0x19, 0x58,
                             kSetAbsoluteVolume, 0x00, 0x00, 0x01, 51}));
    EXPECT_TRUE(r.setVolume(40).empty());            // (already)
    // It tells of the change we made: not said back to us (no loop).
    out = r.feed(volumeNotice(3, kChanged, 51));
    EXPECT_EQ(out.size(), 1u);
    EXPECT_TRUE(r.takeEvents().empty());
}

TEST(Avrcp, NeverFullLevelOnItsWordAlone) {
    Remote r;
    (void)r.setVolume(40);
    (void)r.start();
    (void)r.feed(capabilities({kEventVolumeChanged}));
    (void)r.feed(volumeNotice(1, kInterim, 64));
    (void)r.feed(volumeNotice(1, kChanged, 70));
    EXPECT_TRUE(r.takeEvents().empty());
    EXPECT_FALSE(r.absoluteVolume());
    // Refused ours: no absolute volume, and that said.
    (void)r.feed(bytes({0x22, 0x11, 0x0E, kRejected, kPanel, 0x00, 0x00, 0x19, 0x58,
                        kSetAbsoluteVolume, 0x00, 0x00, 0x01, 0x01}));
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::AbsoluteVolume);
    EXPECT_EQ(ev[0].value, 0);
    EXPECT_TRUE(r.setVolume(50).empty());
}

TEST(Avrcp, ItsOwnStepIsWhatItsVolumeIs) {
    Remote r;
    takesOurs(r, 48);                                  // 51 asked, it chose 48
    // A notice of 48 is no change, one of 51 is.
    (void)r.feed(volumeNotice(1, kChanged, 48));
    EXPECT_TRUE(r.takeEvents().empty());
    (void)r.feed(volumeNotice(3, kChanged, 51));
    EXPECT_EQ(r.takeEvents().size(), 1u);
}

TEST(Avrcp, ItsChangeComingBackFromUsIsntSentAgain) {
    Remote r;
    takesOurs(r);
    (void)r.feed(volumeNotice(1, kChanged, 2));          // 2 of 127 is 2%; 2% is 3 of 127
    EXPECT_EQ(r.takeEvents().back().value, 2);
    EXPECT_TRUE(r.setVolume(2).empty());
    EXPECT_EQ(r.setVolume(3).size(), 1u);                 // a change of ours goes
    EXPECT_EQ(r.setVolume(2).size(), 1u);                 // and back again, too
}

TEST(Avrcp, AHeadsetWithoutAbsoluteVolumeIsTurnedDownHere) {
    Remote r;
    (void)r.start();
    EXPECT_TRUE(r.feed(capabilities({0x01, 0x02})).empty());
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::AbsoluteVolume);
    EXPECT_EQ(ev[0].value, 0);
    EXPECT_FALSE(r.absoluteVolume());
    EXPECT_TRUE(r.knowsAbsoluteVolume());
    EXPECT_TRUE(r.setVolume(30).empty());
}

TEST(Avrcp, CapabilitiesNotImplementedMeansNoAbsoluteVolume) {
    Remote r;
    (void)r.start();
    (void)r.feed(bytes({0x02, 0x11, 0x0E, kNotImplemented, kPanel, 0x00, 0x00, 0x19, 0x58,
                        kGetCapabilities, 0x00, 0x00, 0x01, kEventsSupported}));
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].value, 0);
}

TEST(Avrcp, ARegistrationRefusedStopsAbsoluteVolume) {
    Remote r;
    takesOurs(r);
    (void)r.feed(bytes({0x12, 0x11, 0x0E, kRejected, kPanel, 0x00, 0x00, 0x19, 0x58,
                        kRegisterNotification, 0x00, 0x00, 0x02, kEventVolumeChanged, 0x00}));
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::AbsoluteVolume);
    EXPECT_EQ(ev[0].value, 0);
    EXPECT_FALSE(r.absoluteVolume());
}

TEST(Avrcp, ItsKeysAreSaidOnceAndAccepted) {
    Remote r;
    auto out = r.feed(key(5, kOpVolumeUp, false));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], bytes({0x52, 0x11, 0x0E, kAccepted, kPanel, kPassThrough, kOpVolumeUp, 0x00}));
    auto ev = r.takeEvents();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, Event::Key);
    EXPECT_EQ(ev[0].value, kOpVolumeUp);
    out = r.feed(key(6, kOpVolumeUp, true));        // released: accepted, not said
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0][3], kAccepted);
    EXPECT_TRUE(r.takeEvents().empty());
    (void)r.feed(key(7, kOpPause, false));
    EXPECT_EQ(r.takeEvents().at(0).value, kOpPause);
}

TEST(Avrcp, UnitInfoIsAnsweredAsAPanel) {
    Remote r;
    auto out = r.feed(bytes({0x30, 0x11, 0x0E, kStatus, 0xFF, kUnitInfo, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], bytes({0x32, 0x11, 0x0E, kStable, 0xFF, kUnitInfo, 0x07, kPanel, 0xFF, 0xFF, 0xFF}));
}

TEST(Avrcp, WhatWeDontDoIsNotImplemented) {
    Remote r;
    // It asks our events (as if we were a player it browses).
    auto out = r.feed(bytes({0x40, 0x11, 0x0E, kStatus, kPanel, 0x00, 0x00, 0x19, 0x58,
                             kGetCapabilities, 0x00, 0x00, 0x01, kEventsSupported}));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0][0], 0x42);
    EXPECT_EQ(out[0][3], kNotImplemented);
    EXPECT_EQ(out[0].size(), 14u);
    EXPECT_TRUE(r.takeEvents().empty());
}

TEST(Avrcp, AnotherProfileIsRefusedAndNonsenseIgnored) {
    Remote r;
    auto out = r.feed(bytes({0x70, 0x11, 0x0F, kStatus, kPanel, 0x00}));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], bytes({0x73, 0x11, 0x0F}));
    EXPECT_TRUE(r.feed(bytes({0x00, 0x11})).empty());
    EXPECT_TRUE(r.feed(bytes({0x04, 0x11, 0x0E, 0x00, 0x48, 0x00})).empty());   // a fragment's start
    EXPECT_TRUE(r.feed(bytes({0x02, 0x11, 0x0E, kStable, kPanel, 0x00, 0x00, 0x19})).empty());   // cut short
    EXPECT_TRUE(r.takeEvents().empty());
}

TEST(Avrcp, VolumesMapBothWays) {
    EXPECT_EQ(toAvrcp(0), 0);
    EXPECT_EQ(toAvrcp(100), 127);
    EXPECT_EQ(toAvrcp(50), 64);
    EXPECT_EQ(toAvrcp(150), 127);
    EXPECT_EQ(toPercent(127), 100);
    EXPECT_EQ(toPercent(0), 0);
    for (int p = 0; p <= 100; ++p) EXPECT_EQ(toPercent(toAvrcp(p)), p);
}

// (All but the volume's were only written in the log.)
TEST(Avrcp, ItsKeysAreThePlayers) {
    EXPECT_EQ(playerKey(kOpPlay), 0);
    EXPECT_EQ(playerKey(kOpStop), 1);
    EXPECT_EQ(playerKey(kOpForward), 2);
    EXPECT_EQ(playerKey(kOpBackward), 3);
    EXPECT_EQ(playerKey(kOpPause), 4);
    for (int op : {int(kOpVolumeUp), int(kOpVolumeDown), int(kOpMute), 0}) EXPECT_EQ(playerKey(op), -1) << op;
}
