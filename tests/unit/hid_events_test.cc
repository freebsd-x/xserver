// A Bluetooth keyboard's and mouse's reports as input events (hid_events.h).
#include "xserver/hid_events.h"
#include "xserver/hid_sdp.h"

#include <gtest/gtest.h>

#include <random>

using namespace fbx::xserver::hid;
using Bytes = std::vector<uint8_t>;
using Events = std::vector<Event>;

namespace {

Event key(uint16_t code, int v) { return {false, EV_KEY, code, v}; }
Event button(uint16_t code, int v) { return {true, EV_KEY, code, v}; }
Event rel(uint16_t code, int v) { return {true, EV_REL, code, v}; }

// Report 1: held keys as bits, one byte unused, six keys down; its lamps. Report 2: media keys.
const Bytes kKeys = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x03, 0x75, 0x01, 0x95, 0x03, 0x91, 0x02, 0x75, 0x05, 0x95, 0x01, 0x91, 0x01,
    0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,
    0x19, 0x00, 0x2A, 0xFF, 0x03, 0x15, 0x00, 0x26, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00, 0xC0};

// Five buttons, 12 bits each way, a wheel and a side wheel. Not numbered.
const Bytes kMouse = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05, 0x81, 0x02, 0x75, 0x03, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x81, 0x06,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0C, 0x0A, 0x38, 0x02, 0x81, 0x06, 0xC0, 0xC0};

}  // namespace

TEST(HidReader, AKeyboard) {
    Reader r(kKeys);
    EXPECT_TRUE(r.keyboard());
    EXPECT_FALSE(r.mouse());
    EXPECT_TRUE(r.keys()[KEY_A] && r.keys()[KEY_HANGEUL] && r.keys()[KEY_LEFTSHIFT] && r.keys()[KEY_PLAYPAUSE]);
    EXPECT_EQ(r.feed(Bytes{1, 0x02, 0, 0x04, 0, 0, 0, 0, 0}), (Events{key(KEY_A, 1), key(KEY_LEFTSHIFT, 1)}));
    EXPECT_TRUE(r.feed(Bytes{1, 0x02, 0, 0x04, 0, 0, 0, 0, 0}).empty());            // the same again
    EXPECT_EQ(r.feed(Bytes{1, 0x00, 0, 0x05, 0, 0, 0, 0, 0}), (Events{key(KEY_A, 0), key(KEY_LEFTSHIFT, 0), key(KEY_B, 1)}));
    // Its place in the list doesn't matter.
    EXPECT_EQ(r.feed(Bytes{1, 0x00, 0, 0x90, 0x05, 0, 0, 0, 0}), (Events{key(KEY_HANGEUL, 1)}));
    EXPECT_EQ(r.feed(Bytes{1, 0, 0, 0, 0, 0, 0, 0, 0}), (Events{key(KEY_B, 0), key(KEY_HANGEUL, 0)}));
}

TEST(HidReader, MediaKeysAreAReportOfTheirOwn) {
    Reader r(kKeys);
    (void)r.feed(Bytes{1, 0, 0, 0x04, 0, 0, 0, 0, 0});
    EXPECT_EQ(r.feed(Bytes{2, 0xCD, 0x00}), (Events{key(KEY_PLAYPAUSE, 1)}));       // ("a" is still down)
    EXPECT_EQ(r.feed(Bytes{2, 0xE9, 0x00}), (Events{key(KEY_PLAYPAUSE, 0), key(KEY_VOLUMEUP, 1)}));
    EXPECT_EQ(r.letGo(), (Events{key(KEY_A, 0), key(KEY_VOLUMEUP, 0)}));
    EXPECT_TRUE(r.letGo().empty());
}

TEST(HidReader, TooManyKeysAtOnceChangeNothing) {
    Reader r(kKeys);
    (void)r.feed(Bytes{1, 0, 0, 0x04, 0, 0, 0, 0, 0});
    EXPECT_TRUE(r.feed(Bytes{1, 0, 0, 1, 1, 1, 1, 1, 1}).empty());
    EXPECT_EQ(r.feed(Bytes{1, 0, 0, 0, 0, 0, 0, 0, 0}), (Events{key(KEY_A, 0)}));
}

TEST(HidReader, Lamps) {
    EXPECT_EQ(Reader(kKeys).lamps(false, true, false), (Bytes{1, 0x02}));
    EXPECT_EQ(Reader(kKeys).lamps(true, false, true), (Bytes{1, 0x05}));
    EXPECT_TRUE(Reader(kMouse).lamps(true, true, true).empty());
}

TEST(HidReader, AMouse) {
    Reader r(kMouse);
    EXPECT_TRUE(r.mouse() && r.wheel() && r.sideWheel());
    EXPECT_FALSE(r.keyboard());
    EXPECT_TRUE(r.buttons()[BTN_LEFT] && r.buttons()[BTN_EXTRA]);
    // x = 5, y = -3, in 12 bits each.
    EXPECT_EQ(r.feed(Bytes{0x01, 0x05, 0xD0, 0xFF, 0x00, 0x00}), (Events{button(BTN_LEFT, 1), rel(REL_X, 5), rel(REL_Y, -3)}));
    EXPECT_EQ(r.feed(Bytes{0x00, 0x00, 0x00, 0x00, 0xFF, 0x01}), (Events{button(BTN_LEFT, 0), rel(REL_WHEEL, -1), rel(REL_HWHEEL, 1)}));
}

TEST(HidReader, ReportsThatArentWhole) {
    Reader r(kKeys);
    for (size_t n = 0; n < 9; ++n) EXPECT_TRUE(r.feed(Bytes(n, 1)).empty()) << n;
    EXPECT_TRUE(r.feed(Bytes{9, 1, 2, 3, 4, 5, 6, 7, 8}).empty());                  // a number it never named
    EXPECT_TRUE(Reader(Bytes{}).feed(Bytes{1, 2, 3}).empty());
}

// Whatever comes over the air: spoiled descriptors, and any reports.
TEST(HidReader, AnythingAtAll) {
    std::mt19937 rnd(7);
    for (int i = 0; i < 20000; ++i) {
        Bytes d = i % 3 == 0 ? Bytes(rnd() % 200) : i % 3 == 1 ? kKeys : kMouse;
        if (i % 3 == 0) for (auto& b : d) b = static_cast<uint8_t>(rnd());
        else for (int k = 0; k < 1 + static_cast<int>(rnd() % 6); ++k) d[rnd() % d.size()] = static_cast<uint8_t>(rnd());
        Reader r(d);
        for (int k = 0; k < 6; ++k) {
            Bytes p(rnd() % 40);
            for (auto& b : p) b = static_cast<uint8_t>(rnd());
            if (!p.empty() && k % 2) p[0] = static_cast<uint8_t>(rnd() % 3);
            for (const Event& e : r.feed(p)) ASSERT_LT(e.code, KEY_CNT);
        }
        (void)r.lamps(true, true, true);
        (void)r.letGo();
    }
}

TEST(HidSdp, TheDescriptorOfItsRecord) {
    EXPECT_EQ(reportDescriptor(Bytes{0x35, 9, 0x35, 7, 0x08, 0x22, 0x25, 3, 7, 8, 9}), (Bytes{7, 8, 9}));
    // Another kind first; longer sizes.
    EXPECT_EQ(reportDescriptor(Bytes{0x36, 0, 15, 0x35, 5, 0x08, 0x23, 0x25, 1, 1, 0x35, 6, 0x08, 0x22, 0x26, 0, 1, 5}), (Bytes{5}));
    for (const Bytes& b : {Bytes{}, Bytes{0x35}, Bytes{0x35, 200, 1}, Bytes{0x37, 0xFF, 0xFF, 0xFF, 0xFF}, Bytes{0x35, 4, 0x35, 2, 0x08, 0x22}})
        EXPECT_TRUE(reportDescriptor(b).empty());
    EXPECT_FALSE(connectsItself(Bytes{0x28, 0}));
    for (const Bytes& b : {Bytes{0x28, 1}, Bytes{}, Bytes{0x28}, Bytes{0x08, 0}}) EXPECT_TRUE(connectsItself(b));
    std::mt19937 rnd(3);
    for (int i = 0; i < 50000; ++i) {
        Bytes b(rnd() % 30);
        for (auto& x : b) x = static_cast<uint8_t>(rnd() % 2 ? rnd() : 0x35);
        EXPECT_LE(reportDescriptor(b).size(), b.size());
    }
}
