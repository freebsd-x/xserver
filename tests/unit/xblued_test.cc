// xblued's pure parts: HCI packet building/parsing (hci.h) and the adapter
// state machine + device database (xblued_adapter.h), against a recording
// HciIo. The daemon end-to-end (socket, fake controller) is xblued_smoke_test.

#include <algorithm>
#include "xserver/hci.h"
#include "xserver/xblued_adapter.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <map>
#include <string>
#include <tuple>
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
    int inits = 0;
    void initNode() override { ++inits; }
    std::vector<uint16_t> opcodes() const {
        std::vector<uint16_t> v;
        for (const auto& p : sent) v.push_back(opcodeOf(p));
        return v;
    }
};

struct Harness {
    RecordingIo io;
    int changed = 0, done = 0;
    std::vector<Device> found, device_changes;
    std::vector<std::pair<BdAddr, int32_t>> pairings;
    std::vector<std::string> codes;
    std::vector<std::tuple<bool, bool, bool>> links;       // connected, encrypted, ours
    Adapter ad{io, Callbacks{[this] { ++changed; },
                             [this](const Device& d) { found.push_back(d); },
                             [this] { ++done; },
                             [this](const Device& d) { device_changes.push_back(d); },
                             [this](const BdAddr& a, int32_t r) { pairings.emplace_back(a, r); },
                             [this](const BdAddr&, const std::string& c) { codes.push_back(c); },
                             [this](const Device& d) { links.emplace_back(d.connected, d.encrypted, d.ours); }}};

    // Attach and answer the whole bring-up.
    void up() {
        ad.attach("ubt0hci", "test", 0);
        for (int i = 0; i < 10; ++i) {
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
    EXPECT_EQ(h.io.inits, 0);
    h.ad.onPacket(cmdComplete(opcodeOf(h.io.sent.back())), 0);           // features
    EXPECT_EQ(h.io.inits, 0);
    h.ad.onPacket(cmdComplete(opcodeOf(h.io.sent.back())), 0);           // buffer sizes
    EXPECT_EQ(h.io.inits, 1);                                           // the kernel's node: ready again
    for (int i = 0; i < 6; ++i) h.ad.onPacket(cmdComplete(opcodeOf(h.io.sent.back())), 0);
    EXPECT_EQ(h.io.inits, 1);
    EXPECT_EQ(h.io.opcodes(), (std::vector<uint16_t>{
        hci::op::Reset, hci::op::ReadBdAddr, hci::op::ReadLocalFeatures, hci::op::ReadBufferSize,
        hci::op::WriteInquiryMode, hci::op::SetEventMask,
        hci::op::WriteSimplePairingMode, hci::op::WriteClassOfDevice, hci::op::WriteLocalName,
        hci::op::WriteScanEnable}));
    // The pairing events asked for, on top of the default ones.
    const Packet& mask = h.io.sent[5];
    ASSERT_EQ(mask.size(), 12u);
    uint64_t m = 0;
    for (int i = 0; i < 8; ++i) m |= uint64_t{mask[4 + i]} << (8 * i);
    for (uint8_t e : {hci::ev::IoCapabilityRequest, hci::ev::UserConfirmationRequest,
                      hci::ev::SimplePairingComplete, hci::ev::LinkKeyNotification,
                      hci::ev::ConnectionComplete, uint8_t{0x13} /* completed packets */})
        EXPECT_TRUE(m & (uint64_t{1} << (e - 1))) << int(e);
    EXPECT_EQ(h.io.sent[6].back(), 0x01);                      // simple pairing on
    EXPECT_EQ(h.io.sent[4].back(), 0x01);                      // results with RSSI, not extended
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

// ── Pairing ──────────────────────────────────────────────────────────────────

namespace {
std::vector<uint8_t> addrBytes(const BdAddr& a) { return {a.b.begin(), a.b.end()}; }
Packet addrEvent(uint8_t code, const BdAddr& a, std::vector<uint8_t> more = {}) {
    std::vector<uint8_t> p = addrBytes(a);
    p.insert(p.end(), more.begin(), more.end());
    return event(code, p);
}
Packet connComplete(const BdAddr& a, uint16_t handle, uint8_t status = 0, uint8_t link = 1) {
    std::vector<uint8_t> p{status, static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8)};
    p.insert(p.end(), a.b.begin(), a.b.end());
    p.insert(p.end(), {link, 0});
    return event(hci::ev::ConnectionComplete, p);
}
Packet handleEvent(uint8_t code, uint16_t handle, uint8_t status = 0, std::vector<uint8_t> more = {}) {
    std::vector<uint8_t> p{status, static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8)};
    p.insert(p.end(), more.begin(), more.end());
    return event(code, p);
}
const hci::LinkKey& testKey() {
    static const hci::LinkKey k = [] { hci::LinkKey x{}; for (int i = 0; i < 16; ++i) x[i] = static_cast<uint8_t>(0xA0 + i); return x; }();
    return k;
}
Packet keyNote(const BdAddr& a, uint8_t type = 4) {
    std::vector<uint8_t> more(testKey().begin(), testKey().end());
    more.push_back(type);
    return addrEvent(hci::ev::LinkKeyNotification, a, more);
}
// Answer the last command sent (status for the ones the controller only acknowledges).
void ack(Harness& h, int64_t now = 0) {
    const uint16_t opc = opcodeOf(h.io.sent.back());
    const bool status = opc == hci::op::CreateConnection || opc == hci::op::AuthenticationRequested ||
                        opc == hci::op::SetConnectionEncryption || opc == hci::op::Disconnect ||
                        opc == hci::op::Inquiry || opc == hci::op::RemoteNameRequest;
    h.ad.onPacket(status ? cmdStatus(opc) : cmdComplete(opc), now);
}
}  // namespace

TEST(XbluedPairing, JustWorks) {
    Harness h;
    h.up();
    h.ad.onPacket(rssiHit(kA, -50, 0x240404), 0);              // seen: its clock offset is known
    ASSERT_EQ(h.ad.pair(kA, 0), 0);
    EXPECT_EQ(h.ad.pair(kB, 0), -EBUSY);                        // one at a time
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::CreateConnection);
    EXPECT_EQ(h.io.sent.back()[4 + 6 + 2], 2);                  // its page scan repetition mode
    EXPECT_EQ(h.io.sent.back()[4 + 6 + 4], 0x78);               // clock offset, valid
    EXPECT_EQ(h.io.sent.back()[4 + 6 + 5], 0x56 | 0x80);
    ack(h);
    h.ad.onPacket(connComplete(kA, 0x0042), 0);
    EXPECT_TRUE(h.ad.devices().at(kA).connected);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::AuthenticationRequested);
    EXPECT_EQ(h.io.sent.back()[4], 0x42);
    ack(h);
    // No key yet; then Secure Simple Pairing as a device with no input or output.
    h.ad.onPacket(addrEvent(hci::ev::LinkKeyRequest, kA), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::LinkKeyRequestNegativeReply);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::IoCapabilityRequest, kA), 0);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::IoCapabilityRequestReply);
    EXPECT_EQ(h.io.sent.back()[4 + 6], 0x03);                   // no input, no output
    EXPECT_EQ(h.io.sent.back()[4 + 8], 0x02);                   // dedicated bonding
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::UserConfirmationRequest, kA, {0x40, 0xE2, 0x01, 0x00}), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::UserConfirmationRequestReply);
    ack(h);
    h.ad.onPacket(event(hci::ev::SimplePairingComplete, [] { std::vector<uint8_t> p{0}; p.insert(p.end(), kA.b.begin(), kA.b.end()); return p; }()), 0);
    h.ad.onPacket(keyNote(kA), 0);
    EXPECT_TRUE(h.pairings.empty());                            // not until authenticated
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 0x0042), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::SetConnectionEncryption);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].first, kA);
    EXPECT_EQ(h.pairings[0].second, 0);
    const Device& d = h.ad.devices().at(kA);
    EXPECT_TRUE(d.paired);
    ASSERT_TRUE(d.link_key);
    EXPECT_EQ(*d.link_key, testKey());
    EXPECT_EQ(d.key_type, 4);
    EXPECT_FALSE(h.ad.pairing());
    ASSERT_FALSE(h.device_changes.empty());
    EXPECT_TRUE(h.device_changes.back().paired);
    ack(h);
    // Next time it's asked for, the key is given.
    h.ad.onPacket(addrEvent(hci::ev::LinkKeyRequest, kA), 0);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::LinkKeyRequestReply);
    EXPECT_EQ(Packet(h.io.sent.back().begin() + 10, h.io.sent.back().end()),
              Packet(testKey().begin(), testKey().end()));
    ack(h);
    // It drops: not connected, still paired; a disconnect of nothing is refused.
    h.ad.onPacket(handleEvent(hci::ev::DisconnectionComplete, 0x0042, 0, {0x13}), 0);
    EXPECT_FALSE(h.ad.devices().at(kA).connected);
    EXPECT_TRUE(h.ad.devices().at(kA).paired);
    EXPECT_EQ(h.ad.disconnect(kA, 0), -ENOTCONN);
    EXPECT_EQ(h.pairings.size(), 1u);
}

TEST(XbluedPairing, ConnectKeepsTheKey) {
    Harness h;
    Device known;
    known.addr = kA;
    known.name = "QCY-T13";
    known.link_key = testKey();
    known.key_type = 4;
    h.ad.addKnown(known);
    h.up();
    ASSERT_EQ(h.ad.connect(kA, 0), 0);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::CreateConnection);
    ack(h);
    h.ad.onPacket(connComplete(kA, 3), 0);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::LinkKeyRequest, kA), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::LinkKeyRequestReply);   // not paired again
    ack(h);
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 3), 0);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].second, 0);
    EXPECT_EQ(*h.ad.devices().at(kA).link_key, testKey());
    EXPECT_EQ(h.ad.connect(kA, 0), 0);                          // already: nothing to do
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::SetConnectionEncryption);
}

// Off ends the earbuds' link (not just the scans), and on calls them back.
TEST(XbluedPairing, OffAndOnCallsTheEarbudsBack) {
    Harness h;
    Device known;
    known.addr = kA;
    known.cod = 0x240404;                                       // audio: headset
    known.link_key = testKey();
    known.key_type = 4;
    h.ad.addKnown(known);
    h.up();
    ASSERT_EQ(h.ad.connect(kA, 0), 0);
    ack(h);
    h.ad.onPacket(connComplete(kA, 3), 0);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::LinkKeyRequest, kA), 0);
    ack(h);
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 3), 0);
    ack(h);
    h.io.sent.clear();

    EXPECT_EQ(h.ad.setPowered(false, 0), 0);
    ASSERT_FALSE(h.io.sent.empty());
    EXPECT_EQ(opcodeOf(h.io.sent.front()), hci::op::Disconnect);
    ack(h);
    h.ad.onPacket(handleEvent(hci::ev::DisconnectionComplete, 3, 0, {0x16}), 0);
    ack(h);
    EXPECT_FALSE(h.ad.devices().at(kA).connected);

    h.io.sent.clear();
    EXPECT_EQ(h.ad.setPowered(true, 0), 0);
    ack(h);
    const auto ops = h.io.opcodes();
    EXPECT_NE(std::find(ops.begin(), ops.end(), hci::op::CreateConnection), ops.end());
    EXPECT_TRUE(h.ad.pairing());

    // Off and on again with nothing linked: nothing is called.
    Harness g;
    g.ad.addKnown(known);
    g.up();
    EXPECT_EQ(g.ad.setPowered(false, 0), 0);
    ack(g);
    g.io.sent.clear();
    EXPECT_EQ(g.ad.setPowered(true, 0), 0);
    ack(g);
    const auto none = g.io.opcodes();
    EXPECT_EQ(std::find(none.begin(), none.end(), hci::op::CreateConnection), none.end());
}

// The earbuds were paired with a phone since and forgot us: our key gets "PIN or
// Key Missing". It's dropped, and they're not paired any more.
TEST(XbluedPairing, AForgottenKeyIsDropped) {
    Harness h;
    Device known;
    known.addr = kA;
    known.name = "QCY-T13";
    known.link_key = testKey();
    known.key_type = 4;
    known.paired = true;
    h.ad.addKnown(known);
    h.up();
    ASSERT_EQ(h.ad.connect(kA, 0), 0);
    ack(h);
    h.ad.onPacket(connComplete(kA, 3), 0);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::LinkKeyRequest, kA), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::LinkKeyRequestReply);
    ack(h);
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 3, 0x06), 0);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].second, -EACCES);
    const Device& d = h.ad.devices().at(kA);
    EXPECT_FALSE(d.link_key);
    EXPECT_FALSE(d.paired);
}

// As on the iMac: pairing asked for right after a discovery, while the name request
// to the same device is out (its own link): wait for it, and retry a busy link.
TEST(XbluedPairing, WaitsForTheNameRequest) {
    Harness h;
    h.up();
    ASSERT_EQ(h.ad.startDiscovery(0), 0);
    ack(h);
    h.ad.onPacket(rssiHit(kA, -57, 0x240404), 0);
    h.ad.onPacket(rssiHit(kB, -80, 0x002540), 0);
    h.ad.onPacket(event(hci::ev::InquiryComplete, {0}), 0);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::RemoteNameRequest);
    ack(h);
    ASSERT_EQ(h.ad.pair(kA, 100), 0);
    EXPECT_NE(opcodeOf(h.io.sent.back()), hci::op::CreateConnection);   // not yet
    h.ad.onPacket(nameComplete(kA, "QCY-T13"), 200);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::CreateConnection);   // now; kB's name waits
    // Its link isn't gone yet.
    h.ad.onPacket(cmdStatus(hci::op::CreateConnection, 0x0B), 210);
    EXPECT_TRUE(h.pairings.empty());
    EXPECT_LE(h.ad.pollTimeoutMs(210), Adapter::kConnectRetryMs);
    const size_t before = h.io.sent.size();
    h.ad.onTick(210 + Adapter::kConnectRetryMs);
    ASSERT_EQ(h.io.sent.size(), before + 1);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::CreateConnection);
    ack(h, 1300);
    h.ad.onPacket(connComplete(kA, 0x0B01), 1400);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::AuthenticationRequested);
    ack(h, 1400);
    h.ad.onPacket(keyNote(kA), 1500);
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 0x0B01), 1500);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].second, 0);
    ack(h, 1500);
    // Then kB's name.
    h.ad.onTick(1600);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::RemoteNameRequest);
    EXPECT_EQ(Packet(h.io.sent.back().begin() + 4, h.io.sent.back().begin() + 10), Packet(kB.b.begin(), kB.b.end()));
}

TEST(XbluedPairing, BusyLinkGivesUp) {
    Harness h;
    h.up();
    ASSERT_EQ(h.ad.pair(kA, 0), 0);
    int64_t t = 0;
    for (int i = 0; i < Adapter::kConnectTries; ++i) {
        ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::CreateConnection) << i;
        h.ad.onPacket(cmdStatus(hci::op::CreateConnection, 0x0B), t);
        t += Adapter::kConnectRetryMs;
        h.ad.onTick(t);
    }
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].second, -EBUSY);
}

TEST(XbluedPairing, TheirOwnConnectionCarriesOn) {
    // Asked to connect while the earbuds connect to us by themselves: ours
    // completes with "already exists", then theirs comes; pairing goes on with it.
    Harness h;
    h.up();
    ASSERT_EQ(h.ad.pair(kA, 0), 0);
    ack(h);
    h.ad.onPacket(connComplete(kA, 0, 0x0B), 0);
    EXPECT_TRUE(h.pairings.empty());
    h.ad.onPacket(connComplete(kA, 7), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::AuthenticationRequested);
    // And the other order: theirs first, then ours "already exists".
    Harness g;
    g.up();
    g.ad.onPacket(connComplete(kA, 9), 0);
    ASSERT_EQ(g.ad.pair(kA, 0), 0);
    ack(g);
    g.ad.onPacket(connComplete(kA, 0, 0x0B), 0);
    EXPECT_TRUE(g.pairings.empty());
    EXPECT_EQ(opcodeOf(g.io.sent.back()), hci::op::AuthenticationRequested);
}

// A paired keyboard connects by itself: it's asked to prove its key, once, and its link is
// encrypted; one that can't is disconnected, and what's known of the real one stays.
TEST(XbluedPairing, OneThatConnectsByItselfProvesItsKey) {
    for (const uint8_t failed : {uint8_t{0x00}, uint8_t{0x05}, uint8_t{0x06}}) {
        Harness h;
        Device known;
        known.addr = kA;
        known.link_key = testKey();
        h.ad.addKnown(known);
        h.up();
        h.ad.secure(kA, 0);                                     // (no link: nothing)
        const size_t before = h.io.sent.size();
        h.ad.onPacket(connComplete(kA, 5), 0);
        EXPECT_EQ(h.io.sent.size(), before);
        h.ad.secure(kA, 0);
        h.ad.secure(kA, 0);
        ASSERT_EQ(h.io.sent.size(), before + 1);
        EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::AuthenticationRequested);
        ack(h);
        h.ad.onPacket(event(hci::ev::AuthenticationComplete, {failed, 5, 0}), 0);
        EXPECT_EQ(opcodeOf(h.io.sent.back()), failed ? hci::op::Disconnect : hci::op::SetConnectionEncryption);
        EXPECT_TRUE(h.pairings.empty() && h.links.empty());
        EXPECT_TRUE(h.ad.devices().at(kA).paired && h.ad.devices().at(kA).link_key);
        if (failed) continue;
        h.ad.onPacket(event(hci::ev::EncryptionChange, {0, 5, 0, 1}), 0);
        ASSERT_EQ(h.links.size(), 1u);
        EXPECT_EQ(h.links.back(), std::make_tuple(true, true, false));      // (it came by itself)
        h.ad.onPacket(event(hci::ev::EncryptionChange, {0x0C, 5, 0, 1}), 0);
        EXPECT_FALSE(std::get<1>(h.links.back()));
        h.ad.onPacket(handleEvent(hci::ev::DisconnectionComplete, 5), 0);
        EXPECT_EQ(h.links.back(), std::make_tuple(false, false, false));
    }
}

// A mouse that waits to be called is, when nothing else is going on; it proves its key. What the
// user asks for comes first, and one that isn't there is nobody's failure.
TEST(XbluedPairing, OneThatWaitsIsCalled) {
    Harness h;
    for (const auto& a : {kA, kB}) {
        Device known;
        known.addr = a;
        known.name = "x";
        known.link_key = testKey();
        h.ad.addKnown(known);
    }
    h.up();
    const auto last = [&] { return opcodeOf(h.io.sent.back()); };
    EXPECT_TRUE(h.ad.call(kA, 0));
    EXPECT_FALSE(h.ad.call(kB, 0));
    EXPECT_EQ(last(), hci::op::CreateConnection);
    ack(h);
    h.ad.onPacket(connComplete(kA, 0, 0x04), 5000);              // not there
    EXPECT_TRUE(h.pairings.empty() && h.links.empty());
    EXPECT_TRUE(h.ad.devices().at(kA).paired);
    EXPECT_EQ(h.ad.pollTimeoutMs(5000), -1);

    EXPECT_TRUE(h.ad.call(kA, 6000));
    ack(h);
    h.ad.onPacket(connComplete(kA, 7), 6000);
    EXPECT_EQ(last(), hci::op::AuthenticationRequested);
    ack(h);
    h.ad.onPacket(event(hci::ev::AuthenticationComplete, {0, 7, 0}), 6000);
    EXPECT_EQ(last(), hci::op::SetConnectionEncryption);
    ack(h);
    h.ad.onPacket(event(hci::ev::EncryptionChange, {0, 7, 0, 1}), 6000);
    ASSERT_FALSE(h.links.empty());
    EXPECT_EQ(h.links.back(), std::make_tuple(true, true, true));
    EXPECT_FALSE(h.ad.call(kA, 6000));                           // (it's there)
    h.ad.onPacket(handleEvent(hci::ev::DisconnectionComplete, 7), 7000);

    // Another one is asked for meanwhile: the call is given up, then that one connected to.
    EXPECT_TRUE(h.ad.call(kA, 8000));
    ack(h);
    EXPECT_EQ(h.ad.connect(kB, 8100), 0);
    EXPECT_EQ(last(), hci::op::CreateConnectionCancel);
    h.ad.onPacket(cmdComplete(hci::op::CreateConnectionCancel), 8100);
    EXPECT_EQ(last(), hci::op::CreateConnectionCancel);
    h.ad.onPacket(connComplete(kA, 0, 0x02), 8100);
    EXPECT_EQ(last(), hci::op::CreateConnection);
    EXPECT_EQ(h.io.sent.back()[4], kB.b[0]);
    EXPECT_TRUE(h.pairings.empty());
    ack(h);
    h.ad.onPacket(connComplete(kB, 0, 0x04), 9000);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].first, kB);

    // The same one: the call goes on, for the user now. No answer at all: it ends by itself.
    EXPECT_TRUE(h.ad.call(kA, 10000));
    ack(h);
    const size_t n = h.io.sent.size();
    EXPECT_EQ(h.ad.connect(kA, 10000), 0);
    EXPECT_EQ(h.io.sent.size(), n);
    h.ad.onTick(10000 + Adapter::kCallTimeoutMs);
    EXPECT_EQ(h.io.sent.size(), n + 1);
    EXPECT_EQ(last(), hci::op::CreateConnection);
    ack(h);
    h.ad.onPacket(connComplete(kA, 0, 0x04), 30000);
    // Off: nobody's called.
    EXPECT_EQ(h.ad.setPowered(false, 30000), 0);
    EXPECT_FALSE(h.ad.call(kA, 30000));
}

// A keyboard: a code is shown, to be typed on it, new or old kind; a mouse isn't asked.
TEST(XbluedPairing, AKeyboardIsToldACode) {
    for (const uint32_t cod : {0x002540u, 0x0025C0u, 0x002580u}) {
        const bool keys = cod & 0x40;
        Harness h;
        Device seen;
        seen.addr = kA;
        seen.cod = cod;
        h.ad.addKnown(seen);
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 0), 0);
        ack(h);
        h.ad.onPacket(connComplete(kA, 3), 0);
        ack(h);
        h.ad.onPacket(addrEvent(hci::ev::IoCapabilityRequest, kA), 0);
        ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::IoCapabilityRequestReply);
        const auto& p = h.io.sent.back();
        EXPECT_EQ(p[p.size() - 3], keys ? 0x00 : 0x03);
        EXPECT_EQ(p.back(), keys ? 0x03 : 0x02);
        ack(h);
        std::vector<uint8_t> say(kA.b.begin(), kA.b.end());
        for (const uint8_t b : {0x39, 0x30, 0x00, 0x00}) say.push_back(b);       // 12345
        h.ad.onPacket(event(hci::ev::UserPasskeyNotification, say), 30000);
        ASSERT_EQ(h.codes.size(), 1u);
        EXPECT_EQ(h.codes.back(), "012345");
        h.ad.onTick(Adapter::kPairTimeoutMs + 1);
        EXPECT_TRUE(h.pairings.empty());                                         // (time to type it)
        say[9] = 0xFF;                                                           // no such number
        h.ad.onPacket(event(hci::ev::UserPasskeyNotification, say), 30000);
        EXPECT_EQ(h.codes.size(), 1u);
        h.ad.onPacket(addrEvent(hci::ev::PinCodeRequest, kA), 30000);
        const auto& pin = h.io.sent.back();
        ASSERT_EQ(opcodeOf(pin), hci::op::PinCodeRequestReply);
        const size_t at = pin.size() - 17;
        const std::string sent(pin.begin() + static_cast<long>(at) + 1, pin.begin() + static_cast<long>(at) + 1 + pin[at]);
        EXPECT_EQ(sent, keys ? h.codes.back() : "0000");
        EXPECT_EQ(sent.size(), keys ? 6u : 4u);
        h.ad.onTick(30000 + Adapter::kTypeTimeoutMs);
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -ETIMEDOUT);
    }
    // One nobody asked for shows nothing.
    Harness h;
    h.up();
    std::vector<uint8_t> say(kA.b.begin(), kA.b.end());
    say.resize(10);
    h.ad.onPacket(event(hci::ev::UserPasskeyNotification, say), 0);
    EXPECT_TRUE(h.codes.empty());
}

TEST(XbluedPairing, LegacyPin) {
    Harness h;
    h.up();
    ASSERT_EQ(h.ad.pair(kA, 0), 0);
    ack(h);
    h.ad.onPacket(connComplete(kA, 7), 0);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::PinCodeRequest, kA), 0);
    ASSERT_EQ(opcodeOf(h.io.sent.back()), hci::op::PinCodeRequestReply);
    EXPECT_EQ(h.io.sent.back()[4 + 6], 4);
    EXPECT_EQ(std::string(h.io.sent.back().begin() + 11, h.io.sent.back().begin() + 15), "0000");
    ack(h);
    h.ad.onPacket(keyNote(kA, 0), 0);
    h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 7), 0);
    ASSERT_EQ(h.pairings.size(), 1u);
    EXPECT_EQ(h.pairings[0].second, 0);
}

TEST(XbluedPairing, OthersAreRefused) {
    Harness h;
    h.up();
    // Nobody asked to pair: a device nearby asking gets no.
    h.ad.onPacket(connComplete(kB, 9), 0);                      // (it connected to us)
    h.ad.onPacket(addrEvent(hci::ev::IoCapabilityRequest, kB), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::IoCapabilityRequestNegativeReply);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::UserConfirmationRequest, kB, {1, 2, 3, 0}), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::UserConfirmationRequestNegativeReply);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::PinCodeRequest, kB), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::PinCodeRequestNegativeReply);
    ack(h);
    h.ad.onPacket(keyNote(kB), 0);
    EXPECT_FALSE(h.ad.devices().at(kB).link_key);              // no key kept from that
    EXPECT_FALSE(h.ad.devices().at(kB).paired);
    // Nor while pairing with someone else.
    ASSERT_EQ(h.ad.pair(kA, 0), 0);
    ack(h);
    h.ad.onPacket(addrEvent(hci::ev::IoCapabilityRequest, kB), 0);
    EXPECT_EQ(opcodeOf(h.io.sent.back()), hci::op::IoCapabilityRequestNegativeReply);
    EXPECT_TRUE(h.pairings.empty());
}

TEST(XbluedPairing, Failures) {
    {   // Not in range: page timeout.
        Harness h;
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 0), 0);
        ack(h);
        h.ad.onPacket(connComplete(kA, 0, 0x04), 0);
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -EHOSTDOWN);
        EXPECT_FALSE(h.ad.devices().at(kA).paired);
        EXPECT_EQ(h.ad.pair(kA, 0), 0);                         // may try again
    }
    {   // The device said no.
        Harness h;
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 0), 0);
        ack(h);
        h.ad.onPacket(connComplete(kA, 5), 0);
        ack(h);
        h.ad.onPacket(handleEvent(hci::ev::AuthenticationComplete, 5, 0x05), 0);   // authentication failure
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -EACCES);
        EXPECT_FALSE(h.ad.devices().at(kA).paired);
    }
    {   // The link dropped half way.
        Harness h;
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 0), 0);
        ack(h);
        h.ad.onPacket(connComplete(kA, 5), 0);
        ack(h);
        h.ad.onPacket(handleEvent(hci::ev::DisconnectionComplete, 5, 0, {0x08}), 0);
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -ECONNRESET);
    }
    {   // Nothing answers: it gives up.
        Harness h;
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 1000), 0);
        ack(h, 1000);
        EXPECT_LE(h.ad.pollTimeoutMs(1000), Adapter::kPairTimeoutMs);
        h.ad.onTick(1000 + Adapter::kPairTimeoutMs);
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -ETIMEDOUT);
        EXPECT_EQ(h.ad.pollTimeoutMs(1000 + Adapter::kPairTimeoutMs), -1);
    }
    {   // The adapter went.
        Harness h;
        h.up();
        ASSERT_EQ(h.ad.pair(kA, 0), 0);
        h.ad.detach();
        ASSERT_EQ(h.pairings.size(), 1u);
        EXPECT_EQ(h.pairings[0].second, -ENODEV);
        EXPECT_EQ(h.ad.pair(kA, 0), -ENODEV);
    }
}

TEST(XbluedDeviceDb, KeysRoundTrip) {
    std::map<BdAddr, Device> devs;
    Device d;
    d.addr = kA;
    d.cod = 0x240404;
    d.name = "QCY-T13";
    d.paired = true;
    d.link_key = testKey();
    d.key_type = 4;
    devs[kA] = d;
    const std::string text = formatDeviceDb(devs);
    EXPECT_NE(text.find("00:1A:7D:DA:71:13\t240404\tQCY-T13\ta0a1a2a3a4a5a6a7a8a9aaabacadaeaf:4\n"), std::string::npos) << text;
    const auto back = parseDeviceDb(text);
    ASSERT_EQ(back.size(), 1u);
    EXPECT_EQ(back[0].name, "QCY-T13");
    ASSERT_TRUE(back[0].link_key);
    EXPECT_EQ(*back[0].link_key, testKey());
    EXPECT_EQ(back[0].key_type, 4);
    // A line from before keys still loads, without one; a bad key is dropped, not the device.
    const auto old = parseDeviceDb("AC:DE:48:00:11:22\t000540\tKeyboard\n00:1A:7D:DA:71:13\t0\tX\tzz\n");
    ASSERT_EQ(old.size(), 2u);
    EXPECT_EQ(old[0].name, "Keyboard");
    EXPECT_FALSE(old[0].link_key);
    EXPECT_EQ(old[1].name, "X");
    EXPECT_FALSE(old[1].link_key);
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
    EXPECT_EQ(devs[1].name, "Head");                               // a fourth field is the key ("set" isn't one)
    EXPECT_FALSE(devs[1].link_key);

    std::map<BdAddr, Device> m;
    for (auto& d : devs) m[d.addr] = d;
    m[kB].name = "Head\tset";                                     // a tab in a name
    Device unpaired;
    unpaired.addr = *BdAddr::parse("11:11:11:11:11:11");
    m[unpaired.addr] = unpaired;                                   // not written
    auto again = parseDeviceDb(formatDeviceDb(m));
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[1].name, "Head set");                          // flattened on write
    EXPECT_EQ(again[0].cod, 0x002540u);
}
