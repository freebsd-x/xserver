// Signing in by NTLMv2: RFC 1320's MD4 samples, and MS-NLMP section 4.2's own example
// (User / Domain / Password, the server's challenge 0123456789abcdef, the client's aa…aa, time 0).
#include "xserver/smb/ntlm.h"

#include <gtest/gtest.h>
#include <random>

using namespace fbx::xserver::smb;

namespace {
std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
template <class C> std::string hex(const C& c) { return hex(c.data(), c.size()); }
std::string md4s(std::string_view s) { return hex(md4(reinterpret_cast<const uint8_t*>(s.data()), s.size())); }
}  // namespace

TEST(Ntlm, Md4AsRfc1320) {
    EXPECT_EQ(md4s(""), "31d6cfe0d16ae931b73c59d7e0c089c0");
    EXPECT_EQ(md4s("a"), "bde52cb31de33e46245e05fbdbd6fb24");
    EXPECT_EQ(md4s("abc"), "a448017aaf21d8525fc10ae87aa6729d");
    EXPECT_EQ(md4s("message digest"), "d9130a8164549fe818874806e1c7014b");
    EXPECT_EQ(md4s("abcdefghijklmnopqrstuvwxyz"), "d79e1c308aa5bbcdeea8ed63df412da9");
    EXPECT_EQ(md4s("12345678901234567890123456789012345678901234567890123456789012345678901234567890"),
              "e33b4ddc9c38f2199c3e7b164fcc0536");
}

TEST(Ntlm, Rc4) {   // (the well-known "Key" / "Plaintext" sample)
    const std::string k = "Key", p = "Plaintext";
    EXPECT_EQ(hex(rc4(reinterpret_cast<const uint8_t*>(k.data()), k.size(), reinterpret_cast<const uint8_t*>(p.data()), p.size())),
              "bbf316e8d940af0ad3");
}

TEST(Ntlm, TheSpecificationsExample) {
    EXPECT_EQ(hex(ntHash("Password")), "a4f49c406510bdcab6824ee7c30fd852");
    EXPECT_EQ(hex(ntowfv2("Password", "User", "Domain")), "0c868a403bfd7a93a3001ef22ef02e3f");
    Challenge c;
    c.server = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    c.flags = 0xe28a8233;
    // The challenge's target info: NetBIOS domain "Domain", computer "Server", end.
    Bytes ti;
    const auto av = [&](uint16_t id, std::string_view s) {
        const Bytes u = utf16(s);
        ti.push_back(static_cast<uint8_t>(id)); ti.push_back(0);
        ti.push_back(static_cast<uint8_t>(u.size())); ti.push_back(0);
        ti.insert(ti.end(), u.begin(), u.end());
    };
    av(kAvNbDomain, "Domain");
    av(kAvNbComputer, "Server");
    ti.insert(ti.end(), {0, 0, 0, 0});
    const std::array<uint8_t, 8> cc = {0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa};
    const V2 v = ntlmv2(c, {"User", "Domain", "Password", "COMPUTER", ""}, 0, cc, ti);
    EXPECT_EQ(hex(v.nt_response.data(), 16), "68cd0ab851e51c96aabc927bebef6a1c");
    EXPECT_EQ(hex(v.lm_response), "86c35097ac9cec102554764a57cccc19aaaaaaaaaaaaaaaa");
    EXPECT_EQ(hex(v.session_base), "8de40ccadbc14a82f15cb0ad0de95ca3");
    Key random;
    random.fill(0x55);
    EXPECT_EQ(hex(rc4(v.session_base.data(), 16, random.data(), 16)), "c5dad2544fc9799094ce1ce90bc9d03e");
}

namespace {
// A type 2 as a server sends it: flags, challenge, target info with a timestamp.
Bytes challengeMessage(bool with_time) {
    Bytes ti;
    const auto av = [&](uint16_t id, const Bytes& v) {
        ti.push_back(static_cast<uint8_t>(id)); ti.push_back(0);
        ti.push_back(static_cast<uint8_t>(v.size())); ti.push_back(0);
        ti.insert(ti.end(), v.begin(), v.end());
    };
    av(kAvNbDomain, utf16("WORKGROUP"));
    av(kAvNbComputer, utf16("NAS"));
    if (with_time) av(kAvTimestamp, {1, 2, 3, 4, 5, 6, 7, 1});
    ti.insert(ti.end(), {0, 0, 0, 0});
    Bytes m = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0, 2, 0, 0, 0, 0, 0, 0, 0, 56, 0, 0, 0};
    for (uint32_t f = kOurFlags, i = 0; i < 4; ++i) m.push_back(static_cast<uint8_t>(f >> (8 * i)));
    m.insert(m.end(), {1, 2, 3, 4, 5, 6, 7, 8});
    m.resize(40, 0);
    m.push_back(static_cast<uint8_t>(ti.size())); m.push_back(0);
    m.push_back(static_cast<uint8_t>(ti.size())); m.push_back(0);
    m.insert(m.end(), {56, 0, 0, 0});
    m.resize(56, 0);
    m.insert(m.end(), ti.begin(), ti.end());
    return m;
}
}  // namespace

TEST(Ntlm, AChallengeRead) {
    const Bytes m = challengeMessage(true);
    const auto c = ntlmChallenge(m.data(), m.size());
    ASSERT_TRUE(c);
    EXPECT_EQ(c->domain, "WORKGROUP");
    EXPECT_EQ(c->timestamp, 0x0107060504030201ull);
    EXPECT_EQ(hex(c->server), "0102030405060708");
    Bytes bad = m;
    bad[44] = 0xff;   // target info outside the message
    EXPECT_FALSE(ntlmChallenge(bad.data(), bad.size()));
    EXPECT_FALSE(ntlmChallenge(m.data(), 20));
}

// The answer to it: fields where they're said to be, the MIC over all three messages, the
// session key the one sent under RC4, no LM response when the server gave its time.
TEST(Ntlm, TheAnswer) {
    const Bytes neg = ntlmNegotiate();
    const Bytes m = challengeMessage(true);
    const auto c = ntlmChallenge(m.data(), m.size());
    ASSERT_TRUE(c);
    Key random;
    random.fill(0x55);
    const Who who{"anna", "WORKGROUP", "비밀 번호", "XBOOK", ""};
    const Signin s = ntlmAuthenticate(*c, who, neg, std::nullopt, std::nullopt, random);
    EXPECT_EQ(hex(s.session_key), hex(random));
    const Bytes& a = s.message;
    ASSERT_GE(a.size(), 88u);
    const auto field = [&](int i) {
        const uint16_t len = static_cast<uint16_t>(a[12 + 8 * i] | a[13 + 8 * i] << 8);
        const uint32_t at = a[16 + 8 * i] | a[17 + 8 * i] << 8 | a[18 + 8 * i] << 16 | static_cast<uint32_t>(a[19 + 8 * i]) << 24;
        EXPECT_LE(at + len, a.size());
        return Bytes(a.begin() + at, a.begin() + at + len);
    };
    EXPECT_EQ(field(0), Bytes(24, 0));
    EXPECT_EQ(field(3), utf16("anna"));
    EXPECT_EQ(field(4), utf16("XBOOK"));
    // The server's side: the proof checked with the same password, then the key unwrapped.
    const Bytes nt = field(1);
    const Key k = ntowfv2("비밀 번호", "anna", "WORKGROUP");
    Bytes in(c->server.begin(), c->server.end());
    in.insert(in.end(), nt.begin() + 16, nt.end());
    const Key proof = hmacMd5(k.data(), 16, in);
    EXPECT_EQ(hex(proof), hex(nt.data(), 16));
    const Key base = hmacMd5(k.data(), 16, Bytes(proof.begin(), proof.end()));
    const Bytes enc = field(5);
    EXPECT_EQ(hex(rc4(base.data(), 16, enc.data(), enc.size())), hex(random));
    // The MIC: over the three, with its own place zero.
    Bytes zeroed = a;
    std::fill(zeroed.begin() + 72, zeroed.begin() + 88, 0);
    Bytes all = neg;
    all.insert(all.end(), m.begin(), m.end());
    all.insert(all.end(), zeroed.begin(), zeroed.end());
    EXPECT_EQ(hex(hmacMd5(random.data(), 16, all)), hex(a.data() + 72, 16));
    // The blob says a MIC is there (MsvAvFlags 2).
    const std::string blob = hex(nt);
    EXPECT_NE(blob.find("0600040002000000"), std::string::npos);
    // No target given: no target name; channel bindings always, with a MIC.
    EXPECT_NE(blob.find("0a001000" + std::string(32, '0')), std::string::npos);
    EXPECT_EQ(blob.find("0900"), blob.find("09000"));   // (nothing to find, or not an AV id)
    Who named = who;
    named.target = "cifs/nas";
    const Signin s2 = ntlmAuthenticate(*c, named, neg);
    EXPECT_NE(hex(s2.message).find("0900" "1000" + hex(utf16("cifs/nas"))), std::string::npos);
}

TEST(Ntlm, NoTimeNoMic) {
    const Bytes m = challengeMessage(false);
    const auto c = ntlmChallenge(m.data(), m.size());
    ASSERT_TRUE(c);
    const Signin s = ntlmAuthenticate(*c, {"anna", "WORKGROUP", "pw", "XBOOK", ""}, ntlmNegotiate());
    const uint32_t lm_at = s.message[16];
    EXPECT_EQ(lm_at, 72u);   // (fields start right after the version: no MIC)
    EXPECT_EQ(s.message[12], 24);
}

TEST(Spnego, Wrapped) {
    const Bytes neg = ntlmNegotiate();
    const Bytes init = spnegoInit(neg);
    EXPECT_EQ(init[0], 0x60);
    EXPECT_NE(hex(init).find(hex(neg)), std::string::npos);
    EXPECT_NE(hex(init).find("2b06010401823702020a"), std::string::npos);   // (NTLM's OID)
    // A server's NegTokenResp: negState accept-incomplete (1), NTLM, the challenge.
    const Bytes ch = challengeMessage(true);
    using namespace fbx::xserver::smb::detail;
    Bytes body = der(0xa0, Bytes{0x0a, 0x01, 0x01});
    const Bytes mech = der(0xa1, kNtlmOid);
    const Bytes tok = der(0xa2, der(0x04, ch));
    body.insert(body.end(), mech.begin(), mech.end());
    body.insert(body.end(), tok.begin(), tok.end());
    const Bytes resp = der(0xa1, der(0x30, body));
    const auto got = spnegoRead(resp.data(), resp.size());
    ASSERT_TRUE(got);
    EXPECT_EQ(got->state, 1);
    EXPECT_EQ(got->ntlm, ch);
    const auto bare = spnegoRead(ch.data(), ch.size());
    ASSERT_TRUE(bare);
    EXPECT_EQ(bare->ntlm, ch);
    const Bytes r = spnegoResponse(neg);
    EXPECT_EQ(spnegoRead(r.data(), r.size())->ntlm, neg);
}

TEST(Spnego, RandomBytes) {
    std::mt19937 rng(9);
    for (int i = 0; i < 20000; ++i) {
        Bytes b(rng() % 300);
        for (auto& c : b) c = static_cast<uint8_t>(rng());
        if (i % 2) { b.insert(b.begin(), {0xa1, static_cast<uint8_t>(b.size() < 128 ? b.size() : 0x7f)}); }
        (void)spnegoRead(b.data(), b.size());
        (void)ntlmChallenge(b.data(), b.size());
        if (b.size() >= 8) { std::memcpy(b.data(), "NTLMSSP\0\2\0\0\0", std::min<size_t>(12, b.size())); (void)ntlmChallenge(b.data(), b.size()); }
    }
}
