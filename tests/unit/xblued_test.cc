// xblued's pure parts: HCI packet building/parsing (hci.h) and the adapter
// state machine + device database (xblued_adapter.h), against a recording
// HciIo. The daemon end-to-end (socket, fake controller) is xblued_smoke_test.

#include "xserver/hci.h"
#include "xserver/xblued_adapter.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace fbx::xserver;
using namespace fbx::xserver::xblued;
using hci::BdAddr;
using hci::Packet;

namespace {

Packet event(uint8_t code, std::vector<uint8_t> params) {
    Packet p{hci::kEventPkt, code, static_cast<uint8_t>(params.size())};
    p.insert(p.end(), params.begin(), params.end());
    return p;
}
Packet cmdComplete(uint16_t opc, std::vector<uint8_t> ret = {0x00}) {
    std::vector<uint8_t> p{1, static_cast<uint8_t>(opc), static_cast<uint8_t>(opc >> 8)};
    p.insert(p.end(), ret.begin(), ret.end());
    return event(hci::ev::CommandComplete, p);
}
Packet cmdStatus(uint16_t opc, uint8_t status = 0) {
    return event(hci::ev::CommandStatus, {status, 1, static_cast<uint8_t>(opc), static_cast<uint8_t>(opc >> 8)});
}
uint16_t opcodeOf(const Packet& p) { return static_cast<uint16_t>(p[1] | (p[2] << 8)); }

const BdAddr kA = *BdAddr::parse("00:1A:7D:DA:71:13");
const BdAddr kB = *BdAddr::parse("AC:DE:48:00:11:22");

// Extended inquiry result for one device with a complete name in the EIR.
Packet eirHit(const BdAddr& a, int8_t rssi, std::string name, uint32_t cod) {
    std::vector<uint8_t> p{1};
    p.insert(p.end(), a.b.begin(), a.b.end());
    p.insert(p.end(), {1, 0, static_cast<uint8_t>(cod), static_cast<uint8_t>(cod >> 8),
                       static_cast<uint8_t>(cod >> 16), 0x34, 0x12, static_cast<uint8_t>(rssi)});
    std::vector<uint8_t> eir(240, 0);
    eir[0] = static_cast<uint8_t>(name.size() + 1);
    eir[1] = 0x09;
    for (size_t i = 0; i < name.size(); ++i) eir[2 + i] = static_cast<uint8_t>(name[i]);
    p.insert(p.end(), eir.begin(), eir.end());
    return event(hci::ev::ExtendedInquiryResult, p);
}
// Inquiry result with RSSI, no name.
Packet rssiHit(const BdAddr& a, int8_t rssi, uint32_t cod) {
    std::vector<uint8_t> p{1};
    p.insert(p.end(), a.b.begin(), a.b.end());
    p.insert(p.end(), {2, 0, static_cast<uint8_t>(cod), static_cast<uint8_t>(cod >> 8),
                       static_cast<uint8_t>(cod >> 16), 0x78, 0x56, static_cast<uint8_t>(rssi)});
    return event(hci::ev::InquiryResultWithRssi, p);
}
Packet nameComplete(const BdAddr& a, std::string name, uint8_t status = 0) {
    std::vector<uint8_t> p{status};
    p.insert(p.end(), a.b.begin(), a.b.end());
    std::vector<uint8_t> n(248, 0);
    for (size_t i = 0; i < name.size(); ++i) n[i] = static_cast<uint8_t>(name[i]);
    p.insert(p.end(), n.begin(), n.end());
    return event(hci::ev::RemoteNameRequestComplete, p);
}

class RecordingIo : public HciIo {
public:
    std::vector<Packet> sent;
    bool ok = true;
    bool send(const Packet& p) override { if (!ok) return false; sent.push_back(p); return true; }
    std::vector<uint16_t> opcodes() const {
        std::vector<uint16_t> v;
        for (const auto& p : sent) v.push_back(opcodeOf(p));
        return v;
    }
};

struct Harness {
    RecordingIo io;
    int changed = 0, done = 0;
    std::vector<Device> found;
    Adapter ad{io, Callbacks{[this] { ++changed; },
                             [this](const Device& d) { found.push_back(d); },
                             [this] { ++done; }}};

    // Attach and answer the whole bring-up.
    void up() {
        ad.attach("ubt0hci", "test", 0);
        for (int i = 0; i < 6; ++i) {
            const uint16_t opc = opcodeOf(io.sent.back());
            if (opc == hci::op::ReadBdAddr) {
                ad.onPacket(cmdComplete(opc, {0, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11}), 0);
            } else {
                ad.onPacket(cmdComplete(opc), 0);
            }
        }
        io.sent.clear();
    }
};

}  // namespace

// ── hci.h ────────────────────────────────────────────────────────────────────

TEST(Hci, AddressRoundTrip) {
    const auto a = BdAddr::parse("00:1A:7D:DA:71:13");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->b[0], 0x13);            // wire order: least significant first
    EXPECT_EQ(a->b[5], 0x00);
    EXPECT_EQ(a->str(), "00:1A:7D:DA:71:13");
    EXPECT_EQ(BdAddr::parse("00:1a:7d:da:71:13")->str(), "00:1A:7D:DA:71:13");
    EXPECT_FALSE(BdAddr::parse("00:1A:7D:DA:71"));
    EXPECT_FALSE(BdAddr::parse("00-1A-7D-DA-71-13"));
    EXPECT_FALSE(BdAddr::parse("00:1A:7D:DA:71:1G"));
}

TEST(Hci, CommandLayout) {
    EXPECT_EQ(hci::reset(), (Packet{0x01, 0x03, 0x0C, 0x00}));
    EXPECT_EQ(hci::writeScanEnable(2), (Packet{0x01, 0x1A, 0x0C, 0x01, 0x02}));
    EXPECT_EQ(hci::inquiry(8), (Packet{0x01, 0x01, 0x04, 0x05, 0x33, 0x8B, 0x9E, 0x08, 0x00}));
    EXPECT_EQ(hci::writeClassOfDevice(0x10C), (Packet{0x01, 0x24, 0x0C, 0x03, 0x0C, 0x01, 0x00}));
    const Packet n = hci::writeLocalName("laptop");
    ASSERT_EQ(n.size(), 4u + 248u);
    EXPECT_EQ(n[3], 248);
    EXPECT_EQ(std::string(n.begin() + 4, n.begin() + 10), "laptop");
    EXPECT_EQ(n[10], 0);
    const Packet r = hci::remoteNameRequest(kA, 1, 0x9234);
    EXPECT_EQ(r, (Packet{0x01, 0x19, 0x04, 0x0A, 0x13, 0x71, 0xDA, 0x7D, 0x1A, 0x00, 0x01, 0x00, 0x34, 0x92}));
}

TEST(Hci, EventsRejectMalformed) {
    EXPECT_FALSE(hci::parseEvent(Packet{0x01, 0x0E, 0x00}));          // a command, not an event
    EXPECT_FALSE(hci::parseEvent(Packet{0x04, 0x0E}));                // too short
    EXPECT_FALSE(hci::parseEvent(Packet{0x04, 0x0E, 0x05, 1, 2}));    // length says 5, has 2
    EXPECT_TRUE(hci::parseEvent(Packet{0x04, 0x01, 0x01, 0x00}));
}

TEST(Hci, InquiryResultsAllThreeKinds) {
    // Plain result: no RSSI, no name.
    std::vector<uint8_t> p{1};
    p.insert(p.end(), kA.b.begin(), kA.b.end());
    p.insert(p.end(), {1, 0, 0, 0x40, 0x25, 0x00, 0x11, 0x22});
    const auto packet = event(hci::ev::InquiryResult, p);   // (the event only points into it)
    auto e = hci::parseEvent(packet);
    auto hits = hci::parseInquiryResults(*e);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].addr, kA);
    EXPECT_EQ(hits[0].cod, 0x002540u);
    EXPECT_EQ(hits[0].clock_offset, 0x2211);
    EXPECT_FALSE(hits[0].rssi);

    auto r = hci::parseInquiryResults(*hci::parseEvent(rssiHit(kB, -60, 0x240404)));
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].addr, kB);
    EXPECT_EQ(r[0].cod, 0x240404u);
    EXPECT_EQ(*r[0].rssi, -60);
    EXPECT_EQ(r[0].page_scan_rep_mode, 2);

    auto x = hci::parseInquiryResults(*hci::parseEvent(eirHit(kA, -42, "MX Keys", 0x002540)));
    ASSERT_EQ(x.size(), 1u);
    EXPECT_EQ(x[0].name, "MX Keys");
    EXPECT_EQ(*x[0].rssi, -42);

    // A count larger than the data: nothing, not a read past the end.
    std::vector<uint8_t> bad{3};
    bad.insert(bad.end(), 14, 0);
    EXPECT_TRUE(hci::parseInquiryResults(*hci::parseEvent(event(hci::ev::InquiryResultWithRssi, bad))).empty());
}

TEST(Hci, EirNamePrefersComplete) {
    const std::vector<uint8_t> eir{4, 0x08, 'M', 'X', ' ', 8, 0x09, 'M', 'X', ' ', 'K', 'e', 'y', 's', 0};
    EXPECT_EQ(hci::eirName(eir), "MX Keys");
    const std::vector<uint8_t> only_short{3, 0x08, 'M', 'X', 0};
    EXPECT_EQ(hci::eirName(only_short), "MX");
    const std::vector<uint8_t> broken{20, 0x09, 'X'};        // length runs off the end
    EXPECT_EQ(hci::eirName(broken), "");
}

TEST(Hci, DeviceKinds) {
    EXPECT_STREQ(hci::deviceKind(0x002540), "keyboard");
    EXPECT_STREQ(hci::deviceKind(0x002580), "mouse");
    EXPECT_STREQ(hci::deviceKind(0x0025C0), "keyboard");   // combo
    EXPECT_STREQ(hci::deviceKind(0x240404), "headset");
    EXPECT_STREQ(hci::deviceKind(0x5A020C), "phone");
    EXPECT_STREQ(hci::deviceKind(0x00010C), "computer");
    EXPECT_STREQ(hci::deviceKind(0x002508), "gamepad");
    EXPECT_STREQ(hci::deviceKind(0), "");
}

// ── Adapter ──────────────────────────────────────────────────────────────────

TEST(XbluedAdapter, BringUpSendsOneCommandAtATime) {
    Harness h;
    h.ad.attach("ubt0hci", "laptop", 0);
    ASSERT_EQ(h.io.sent.size(), 1u);
    EXPECT_EQ(opcodeOf(h.io.sent[0]), hci::op::Reset);
    h.ad.onPacket(cmdComplete(hci::op::Reset), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::ReadBdAddr);
    h.ad.onPacket(cmdComplete(hci::op::ReadBdAddr, {0, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11}), 0);
    EXPECT_EQ(h.ad.address().str(), "11:22:33:44:55:66");
    for (int i = 0; i < 4; ++i) h.ad.onPacket(cmdComplete(opcodeOf(h.io.sent.back())), 0);
    EXPECT_EQ(h.io.opcodes(), (std::vector<uint16_t>{
        hci::op::Reset, hci::op::ReadBdAddr, hci::op::WriteInquiryMode,
        hci::op::WriteClassOfDevice, hci::op::WriteLocalName, hci::op::WriteScanEnable}));
    EXPECT_EQ(h.io.sent[2].back(), 0x01);                      // results with RSSI, not extended
    EXPECT_EQ(h.io.sent.back().back(), 0x02);                  // connectable while powered
    EXPECT_TRUE(h.ad.present());
    EXPECT_TRUE(h.ad.powered());
    EXPECT_EQ(h.ad.pollTimeoutMs(0), -1);                       // nothing outstanding
}

TEST(XbluedAdapter, DiscoveryThenNames) {
    Harness h;
    h.up();
    EXPECT_EQ(h.ad.startDiscovery(100), 0);
    EXPECT_TRUE(h.ad.discovering());
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::Inquiry);
    h.ad.onPacket(cmdStatus(hci::op::Inquiry), 100);

    h.ad.onPacket(eirHit(kA, -42, "MX Keys", 0x002540), 200);     // named in the result
    h.ad.onPacket(rssiHit(kB, -70, 0x240404), 300);               // needs a name lookup
    ASSERT_EQ(h.found.size(), 2u);
    EXPECT_EQ(h.found[0].name, "MX Keys");
    EXPECT_EQ(h.io.sent.size(), 1u);                              // no name request mid-inquiry

    h.ad.onPacket(event(hci::ev::InquiryComplete, {0}), 10000);
    EXPECT_FALSE(h.ad.discovering());
    EXPECT_EQ(h.done, 1);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::RemoteNameRequest);
    EXPECT_EQ(h.io.sent.back()[4], kB.b[0]);
    EXPECT_EQ(h.io.sent.back()[10], 2);                           // its page scan mode
    EXPECT_EQ(h.io.sent.back()[13], 0x56 | 0x80);                 // clock offset, valid bit
    h.ad.onPacket(cmdStatus(hci::op::RemoteNameRequest), 10000);
    h.ad.onPacket(nameComplete(kB, "WH-1000XM4"), 11000);
    EXPECT_EQ(h.found.back().name, "WH-1000XM4");
    EXPECT_EQ(h.ad.devices().at(kB).name, "WH-1000XM4");
    EXPECT_TRUE(h.ad.devices().at(kB).in_range);
    EXPECT_EQ(*h.ad.devices().at(kB).rssi, -70);
}

TEST(XbluedAdapter, StopDiscoveryCancels) {
    Harness h;
    h.up();
    h.ad.startDiscovery(0);
    h.ad.onPacket(cmdStatus(hci::op::Inquiry), 0);
    EXPECT_EQ(h.ad.stopDiscovery(10), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::InquiryCancel);
    h.ad.onPacket(cmdComplete(hci::op::InquiryCancel), 20);
    EXPECT_FALSE(h.ad.discovering());
    EXPECT_EQ(h.done, 1);
    h.ad.onPacket(event(hci::ev::InquiryComplete, {0}), 30);      // a late one: no second "done"
    EXPECT_EQ(h.done, 1);
}

TEST(XbluedAdapter, RefusedInquiryEndsDiscovery) {
    Harness h;
    h.up();
    h.ad.startDiscovery(0);
    h.ad.onPacket(cmdStatus(hci::op::Inquiry, 0x0C), 0);          // Command Disallowed
    EXPECT_FALSE(h.ad.discovering());
    EXPECT_EQ(h.done, 1);
}

TEST(XbluedAdapter, PowerGatesDiscovery) {
    Harness h;
    EXPECT_EQ(h.ad.startDiscovery(0), -ENODEV);                    // no adapter yet
    h.up();
    EXPECT_EQ(h.ad.setPowered(false, 0), 0);
    EXPECT_EQ(h.io.sent.back(), hci::writeScanEnable(0));
    EXPECT_EQ(h.ad.startDiscovery(0), -ENETDOWN);
    h.ad.onPacket(cmdComplete(hci::op::WriteScanEnable), 0);
    EXPECT_EQ(h.ad.setPowered(true, 0), 0);
    EXPECT_EQ(h.io.sent.back(), hci::writeScanEnable(2));
}

TEST(XbluedAdapter, UnansweredCommandTimesOut) {
    Harness h;
    h.ad.attach("ubt0hci", "laptop", 0);
    EXPECT_EQ(h.ad.pollTimeoutMs(0), static_cast<int>(Adapter::kCommandTimeoutMs));
    h.ad.onTick(Adapter::kCommandTimeoutMs - 1);
    EXPECT_EQ(h.io.sent.size(), 1u);
    h.ad.onTick(Adapter::kCommandTimeoutMs);                       // Reset never answered
    EXPECT_EQ(h.io.sent.size(), 2u);                               // the next one goes
}

TEST(XbluedAdapter, NameRequestTimesOutAndMovesOn) {
    Harness h;
    h.up();
    h.ad.startDiscovery(0);
    h.ad.onPacket(cmdStatus(hci::op::Inquiry), 0);
    h.ad.onPacket(rssiHit(kA, -50, 0x002540), 0);
    h.ad.onPacket(rssiHit(kB, -60, 0x002580), 0);
    h.ad.onPacket(event(hci::ev::InquiryComplete, {0}), 1000);
    h.ad.onPacket(cmdStatus(hci::op::RemoteNameRequest), 1000);
    const size_t before = h.io.sent.size();
    h.ad.onTick(1000 + Adapter::kNameTimeoutMs);
    ASSERT_EQ(h.io.sent.size(), before + 1);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::RemoteNameRequest);
    EXPECT_EQ(h.io.sent.back()[4], kB.b[0]);                       // the other device
}

TEST(XbluedAdapter, LostAdapterDetaches) {
    Harness h;
    h.up();
    h.io.ok = false;                                               // socket gone
    h.ad.startDiscovery(0);
    EXPECT_FALSE(h.ad.present());
    EXPECT_FALSE(h.ad.discovering());
}

TEST(XbluedAdapter, KnownDevicesAndForget) {
    Harness h;
    Device d;
    d.addr = kA;
    d.name = "MX Keys";
    d.cod = 0x002540;
    h.ad.addKnown(d);
    EXPECT_TRUE(h.ad.devices().at(kA).paired);
    EXPECT_TRUE(h.ad.forget(kA));
    EXPECT_FALSE(h.ad.forget(kA));
    EXPECT_TRUE(h.ad.devices().empty());
}

TEST(XbluedDeviceDb, RoundTripAndJunk) {
    const std::string text =
        "# comment\n"
        "00:1A:7D:DA:71:13\t002540\tMX Keys\n"
        "not an address\t002540\tx\n"
        "AC:DE:48:00:11:22\t240404\tHead\tset\n"
        "\n";
    auto devs = parseDeviceDb(text);
    ASSERT_EQ(devs.size(), 2u);
    EXPECT_EQ(devs[0].addr, kA);
    EXPECT_EQ(devs[0].cod, 0x002540u);
    EXPECT_EQ(devs[0].name, "MX Keys");
    EXPECT_EQ(devs[1].name, "Head\tset");                          // only the first two tabs split

    std::map<BdAddr, Device> m;
    for (auto& d : devs) m[d.addr] = d;
    Device unpaired;
    unpaired.addr = *BdAddr::parse("11:11:11:11:11:11");
    m[unpaired.addr] = unpaired;                                   // not written
    auto again = parseDeviceDb(formatDeviceDb(m));
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[1].name, "Head set");                          // tab flattened on write
    EXPECT_EQ(again[0].cod, 0x002540u);
}
