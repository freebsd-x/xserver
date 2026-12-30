// NetBIOS name answers (netbios_answer.h): what Windows asks for "\\OSX\" with LLMNR off.
#include "xserver/netbios.h"

#include <gtest/gtest.h>

using namespace fbx::xserver;

namespace {
std::vector<uint8_t> query(std::string_view name, uint8_t suffix, uint16_t id = 0x1234) {
    std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0x01, 0x10, 0, 1, 0, 0, 0, 0, 0, 0, 32};
    const std::string e = netbios::encode(name, suffix);
    q.insert(q.end(), e.begin(), e.end());
    q.insert(q.end(), {0, 0, 0x20, 0, 1});
    return q;
}
}  // namespace

TEST(NetbiosAnswer, TheEncoding) {
    // RFC 1001 §14.1.s own example: "FRED", padded with spaces to all 16.
    EXPECT_EQ(netbios::encode("FRED", 0x20), "EGFCEFEECACACACACACACACACACACACA");
    EXPECT_EQ(netbios::encode("fred", 0x20), netbios::encode("FRED", 0x20));
    const auto q = query("osx", 0x20);
    const auto a = netbios::readQuery(q.data(), q.size());
    ASSERT_TRUE(a);
    EXPECT_EQ(a->name, "OSX");
    EXPECT_EQ(a->suffix, 0x20);
    EXPECT_TRUE(a->broadcast);
}

TEST(NetbiosAnswer, OurNameOnly) {
    const std::array<uint8_t, 4> at = {192, 168, 0, 3};
    for (const uint8_t suffix : {netbios::kWorkstation, netbios::kFileServer}) {
        const auto q = query("OSX", suffix);
        const auto r = netbios::answer("osx", at, q.data(), q.size());
        ASSERT_EQ(r.size(), 12u + 34 + 10 + 6) << int(suffix);
        EXPECT_EQ(r[0], 0x12);
        EXPECT_EQ(r[2] & 0x80, 0x80);
        EXPECT_EQ(r[7], 1);
        EXPECT_EQ(std::vector<uint8_t>(r.end() - 4, r.end()), std::vector<uint8_t>(at.begin(), at.end()));
    }
    auto q = query("OSX", 0x1B);                              // (a domain master browser: not us)
    EXPECT_TRUE(netbios::answer("OSX", at, q.data(), q.size()).empty());
    q = query("NAS", 0x20);
    EXPECT_TRUE(netbios::answer("OSX", at, q.data(), q.size()).empty());
    q = query("OSX", 0x20);
    q[2] |= 0x80;                                             // (a response isn't asked)
    EXPECT_TRUE(netbios::answer("OSX", at, q.data(), q.size()).empty());
    q = query("OSX", 0x20);
    q[20] = 'Z';                                              // (not a letter A to P)
    EXPECT_TRUE(netbios::answer("OSX", at, q.data(), q.size()).empty());
    q = query("OSX", 0x20);
    for (size_t cut = 0; cut < q.size(); ++cut) EXPECT_TRUE(netbios::answer("OSX", at, q.data(), cut).empty()) << cut;
}

TEST(NetbiosAnswer, AskingAndReadingTheAnswer) {
    // Our own answer read back by the asking half: the address, for the id and name asked.
    const std::array<uint8_t, 4> at = {192, 168, 0, 7};
    const auto q = netbios::query("nas", 0x5150);
    const auto r = netbios::answer("NAS", at, q.data(), q.size());
    ASSERT_FALSE(r.empty());
    const auto got = netbios::readAnswer(r.data(), r.size(), "Nas", 0x5150);
    ASSERT_TRUE(got);
    EXPECT_EQ(*got, at);
    EXPECT_FALSE(netbios::readAnswer(r.data(), r.size(), "NAS", 0x5151));   // (another id)
    EXPECT_FALSE(netbios::readAnswer(r.data(), r.size(), "OSX", 0x5150));   // (another name)
    EXPECT_FALSE(netbios::readAnswer(q.data(), q.size(), "NAS", 0x5150));   // (a query isn't an answer)
    auto neg = r;
    neg[3] |= 0x03;                                                         // (a negative answer)
    EXPECT_FALSE(netbios::readAnswer(neg.data(), neg.size(), "NAS", 0x5150));
    for (size_t cut = 0; cut < r.size(); ++cut) EXPECT_FALSE(netbios::readAnswer(r.data(), cut, "NAS", 0x5150)) << cut;
}
