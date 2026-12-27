#include "xserver/mdns_parse.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::mdns;

namespace {

// A response as responders write it: names compressed against earlier ones.
struct Packet {
    std::vector<uint8_t> b;
    void u16(uint16_t v) { b.push_back(static_cast<uint8_t>(v >> 8)); b.push_back(static_cast<uint8_t>(v)); }
    void u32(uint32_t v) { u16(static_cast<uint16_t>(v >> 16)); u16(static_cast<uint16_t>(v)); }
    void label(std::string_view s) { b.push_back(static_cast<uint8_t>(s.size())); b.insert(b.end(), s.begin(), s.end()); }
    void pointer(size_t to) { b.push_back(static_cast<uint8_t>(0xC0 | (to >> 8))); b.push_back(static_cast<uint8_t>(to)); }
};

// _googlecast._tcp.local PTR "Living Room TV" (compressed), its SRV, TXT and the host's A.
std::vector<uint8_t> castResponse() {
    Packet p;
    p.u16(0); p.u16(0x8400); p.u16(0); p.u16(1); p.u16(0); p.u16(3);
    const size_t service = p.b.size();   // 12
    p.label("_googlecast"); p.label("_tcp"); p.label("local"); p.b.push_back(0);
    p.u16(kTypePtr); p.u16(1); p.u32(120);
    const size_t rdlen = p.b.size(); p.u16(0);
    const size_t instance = p.b.size();
    p.label("Living Room TV"); p.pointer(service);
    p.b[rdlen + 1] = static_cast<uint8_t>(p.b.size() - rdlen - 2);
    // SRV
    p.pointer(instance); p.u16(kTypeSrv); p.u16(0x8001); p.u32(120);
    const size_t srvlen = p.b.size(); p.u16(0);
    p.u16(0); p.u16(0); p.u16(8009);
    const size_t host = p.b.size();
    p.label("Chromecast-abc"); p.label("local"); p.b.push_back(0);
    p.b[srvlen + 1] = static_cast<uint8_t>(p.b.size() - srvlen - 2);
    // TXT
    p.pointer(instance); p.u16(kTypeTxt); p.u16(0x8001); p.u32(4500);
    const std::string kv[] = {"id=abc123", "md=Chromecast", "fn=Living Room TV (Kitchen)", "rs="};
    size_t total = 0;
    for (const auto& s : kv) total += 1 + s.size();
    p.u16(static_cast<uint16_t>(total));
    for (const auto& s : kv) p.label(s);
    // A
    p.pointer(host); p.u16(kTypeA); p.u16(0x8001); p.u32(120); p.u16(4);
    for (int o : {192, 168, 0, 42}) p.b.push_back(static_cast<uint8_t>(o));
    return p.b;
}

}  // namespace

TEST(Mdns, QueryAsksForEachTypesPointers) {
    const auto q = buildQuery({"_googlecast._tcp.local", "_airplay._tcp.local"}, 0x1234);
    ASSERT_GE(q.size(), 12u);
    EXPECT_EQ(q[0], 0x12);
    EXPECT_EQ(q[1], 0x34);
    EXPECT_EQ(q[5], 2);   // two questions
    const std::vector<uint8_t> first = {11, '_', 'g', 'o', 'o', 'g', 'l', 'e', 'c', 'a', 's', 't', 4, '_', 't', 'c', 'p', 5, 'l', 'o', 'c', 'a', 'l', 0, 0, 12, 0, 1};
    EXPECT_TRUE(std::equal(first.begin(), first.end(), q.begin() + 12));
}

TEST(Mdns, ParsesACompressedCastResponse) {
    const auto pkt = castResponse();
    const auto records = parseResponse(pkt.data(), pkt.size());
    ASSERT_EQ(records.size(), 4u);
    EXPECT_EQ(records[0].type, kTypePtr);
    EXPECT_EQ(records[0].target, "Living Room TV._googlecast._tcp.local");
    EXPECT_EQ(records[1].port, 8009);
    EXPECT_EQ(records[3].address, "192.168.0.42");

    const auto found = instances(records, {"_googlecast._tcp.local"});
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].label, "Living Room TV");
    EXPECT_EQ(found[0].host, "Chromecast-abc.local");
    EXPECT_EQ(found[0].port, 8009);
    EXPECT_EQ(found[0].address, "192.168.0.42");
    EXPECT_EQ(found[0].txt.at("md"), "Chromecast");
    EXPECT_EQ(found[0].displayName(), "Living Room TV (Kitchen)");
    EXPECT_TRUE(instances(records, {"_airplay._tcp.local"}).empty());
}

TEST(Mdns, BrokenPacketsGiveNothingOrWhatCameBeforeTheBreak) {
    const auto pkt = castResponse();
    // Cut anywhere: never past the end, never a crash.
    for (size_t n = 0; n < pkt.size(); ++n) (void)parseResponse(pkt.data(), n);
    // A query is not an answer.
    auto q = buildQuery({"_googlecast._tcp.local"});
    EXPECT_TRUE(parseResponse(q.data(), q.size()).empty());
    // A pointer to itself: refused, not followed for ever.
    std::vector<uint8_t> loop = {0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0xC0, 12, 0, 12, 0, 1, 0, 0, 0, 0, 0, 0};
    EXPECT_TRUE(parseResponse(loop.data(), loop.size()).empty());
}
