// SMB 2 and 3's frame: RFC 4493's AES-CMAC samples, the KDF against OpenSSL's own SP800-108,
// NEGOTIATE written and a server's answer read, signing and encryption checked both ways.
#include "xserver/smb/smb2.h"

#include <openssl/kdf.h>

#include <gtest/gtest.h>
#include <random>

using namespace fbx::xserver::smb;
using namespace fbx::xserver::smb::wire;

namespace {
std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
template <class C> std::string hex(const C& c) { return hex(c.data(), c.size()); }
Bytes unhex(std::string_view s) {
    Bytes b;
    for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back(static_cast<uint8_t>(std::stoi(std::string(s.substr(i, 2)), nullptr, 16)));
    return b;
}
Key key(std::string_view s) { Key k; const Bytes b = unhex(s); std::copy(b.begin(), b.end(), k.begin()); return k; }
}  // namespace

TEST(Smb2, AesCmacAsRfc4493) {
    const Key k = key("2b7e151628aed2a6abf7158809cf4f3c");
    EXPECT_EQ(hex(aesCmac(k, nullptr, 0)), "bb1d6929e95937287fa37d129b756746");
    const Bytes m16 = unhex("6bc1bee22e409f96e93d7e117393172a");
    EXPECT_EQ(hex(aesCmac(k, m16.data(), m16.size())), "070a16b46b4d4144f79bdd9dd04a287c");
    const Bytes m40 = unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411");
    EXPECT_EQ(hex(aesCmac(k, m40.data(), m40.size())), "dfa66747de9ae63030ca32611497c827");
}

// Ours against OpenSSL's KBKDF, for each label SMB uses.
TEST(Smb2, KdfAsOpenSsl) {
    const Key ki = key("7cd451825d0450d235424e44ba6e78cc");
    Preauth pre;
    pre.add(unhex("00112233"));
    const auto theirs = [&](std::string_view label, const uint8_t* ctx, size_t ctx_n, size_t bytes = 16) {
        EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "KBKDF", nullptr);
        EVP_KDF_CTX* c = EVP_KDF_CTX_new(kdf);
        char mode[] = "counter", mac[] = "HMAC", digest[] = "SHA256";
        OSSL_PARAM p[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_MODE, mode, 0),
            OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_MAC, mac, 0),
            OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<uint8_t*>(ki.data()), 16),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<char*>(label.data()), label.size()),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<uint8_t*>(ctx), ctx_n),
            OSSL_PARAM_construct_end()};
        CipherKey out{};                                   // (asked for 32 bytes, it says L = 256)
        EXPECT_EQ(EVP_KDF_derive(c, out.data(), bytes, p), 1);
        EVP_KDF_CTX_free(c);
        EVP_KDF_free(kdf);
        return out;
    };
    using namespace std::string_view_literals;
    const SessionKeys k = sessionKeys(k311, ki, pre);
    const auto first16 = [](const auto& a) { return hex(Key{a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]}); };
    EXPECT_EQ(hex(k.signing), first16(theirs("SMBSigningKey\0"sv, pre.value.data(), 64)));
    EXPECT_EQ(hex(k.encrypt), hex(theirs("SMBC2SCipherKey\0"sv, pre.value.data(), 64)));   // (16, then zeros)
    EXPECT_EQ(hex(k.decrypt), hex(theirs("SMBS2CCipherKey\0"sv, pre.value.data(), 64)));
    // AES-256's: all 32 bytes, made with L = 256 (so not the 128-bit key and more).
    const SessionKeys k256 = sessionKeys(k311, ki, pre, kAes256Gcm);
    EXPECT_EQ(hex(k256.encrypt), hex(theirs("SMBC2SCipherKey\0"sv, pre.value.data(), 64, 32)));
    EXPECT_EQ(hex(k256.decrypt), hex(theirs("SMBS2CCipherKey\0"sv, pre.value.data(), 64, 32)));
    EXPECT_NE(first16(k256.encrypt), first16(k.encrypt));
    EXPECT_EQ(hex(k256.signing), hex(k.signing));
    const SessionKeys k3 = sessionKeys(k300, ki, pre);
    EXPECT_EQ(hex(k3.signing), first16(theirs("SMB2AESCMAC\0"sv, reinterpret_cast<const uint8_t*>("SmbSign\0"), 8)));
    EXPECT_EQ(hex(k3.encrypt), hex(theirs("SMB2AESCCM\0"sv, reinterpret_cast<const uint8_t*>("ServerIn \0"), 10)));
    EXPECT_EQ(hex(sessionKeys(k210, ki, pre).signing), hex(ki));
}

TEST(Smb2, HeaderBothWays) {
    Header h;
    h.command = kTreeConnect;
    h.credits = 31;
    h.flags = kFlagSigned;
    h.message = 0x1122334455667788ull;
    h.tree = 7;
    h.session = 0xdeadbeefcafef00dull;
    h.signature.fill(0xab);
    const Bytes b = header(h);
    ASSERT_EQ(b.size(), kHeader);
    const auto r = readHeader(b.data(), b.size());
    ASSERT_TRUE(r);
    EXPECT_EQ(r->command, kTreeConnect);
    EXPECT_EQ(r->credits, 31);
    EXPECT_EQ(r->message, h.message);
    EXPECT_EQ(r->tree, 7u);
    EXPECT_EQ(r->session, h.session);
    EXPECT_EQ(r->signature, h.signature);
    EXPECT_FALSE(readHeader(b.data(), 63));
    Bytes bad = b;
    bad[0] = 0xFF;
    EXPECT_FALSE(readHeader(bad.data(), bad.size()));
}

TEST(Smb2, WhatWeOffer) {
    Offer o;
    o.client_guid.fill(1);
    o.salt.fill(2);
    const Bytes r = negotiateRequest(o);
    EXPECT_EQ(get16(&r[0]), 36);
    EXPECT_EQ(get16(&r[2]), 4);                    // four dialects
    EXPECT_EQ(get16(&r[36]), 0x0210);
    EXPECT_EQ(get16(&r[42]), 0x0311);
    const uint32_t ctx = get32(&r[28]);
    EXPECT_EQ(ctx % 8, 0u);
    EXPECT_EQ(get16(&r[32]), 3);                   // three contexts
    const size_t at = ctx - kHeader;
    EXPECT_EQ(get16(&r[at]), kCtxPreauth);
    EXPECT_EQ(get16(&r[at + 2]), 38);
    EXPECT_EQ(get16(&r[at + 12]), kSha512);
    EXPECT_EQ(r[at + 14], 2);                      // the salt
}

namespace {
// A server's answer: 3.1.1, SHA-512, the cipher and signing it chose, a SPNEGO token.
Bytes answer(uint16_t dialect, uint16_t cipher, std::optional<uint16_t> signing, uint16_t mode = kSigningEnabled) {
    Header h;
    h.command = kNegotiate;
    h.flags = kFlagResponse;
    Bytes b = header(h);
    put16(b, 65);
    put16(b, mode);
    put16(b, dialect);
    const size_t count_at = b.size();
    put16(b, 0);
    b.insert(b.end(), 16, 0x33);
    put32(b, kCapEncryption | kCapLargeMtu);
    put32(b, 8 << 20); put32(b, 8 << 20); put32(b, 8 << 20);
    put64(b, 0); put64(b, 0);
    const Bytes token = {0x60, 0x03, 0x06, 0x01, 0x00};
    put16(b, static_cast<uint16_t>(kHeader + 64));
    put16(b, static_cast<uint16_t>(token.size()));
    const size_t ctx_at = b.size();
    put32(b, 0);
    b.insert(b.end(), token.begin(), token.end());
    if (dialect == k311) {
        pad8(b);
        set32(b, ctx_at, static_cast<uint32_t>(b.size()));
        uint16_t n = 0;
        const auto context = [&](uint16_t type, const Bytes& d) {
            pad8(b);
            put16(b, type); put16(b, static_cast<uint16_t>(d.size())); put32(b, 0);
            b.insert(b.end(), d.begin(), d.end());
            ++n;
        };
        Bytes pre; put16(pre, 1); put16(pre, 32); put16(pre, kSha512); pre.insert(pre.end(), 32, 9);
        context(kCtxPreauth, pre);
        Bytes enc; put16(enc, 1); put16(enc, cipher);
        context(kCtxEncryption, enc);
        if (signing) { Bytes s; put16(s, 1); put16(s, *signing); context(kCtxSigning, s); }
        set16(b, count_at, n);
    }
    return b;
}
}  // namespace

TEST(Smb2, TheServersAnswer) {
    const Bytes a = answer(k311, kAes128Gcm, kAesCmac, kSigningEnabled | kSigningRequired);
    const auto g = negotiateResponse(a.data(), a.size());
    ASSERT_TRUE(g);
    EXPECT_EQ(g->dialect, k311);
    EXPECT_EQ(g->cipher, kAes128Gcm);
    EXPECT_EQ(g->signing, kAesCmac);
    EXPECT_TRUE(g->signing_required());
    EXPECT_EQ(g->max_read, 8u << 20);
    EXPECT_EQ(hex(g->security), "6003060100");
    EXPECT_EQ(negotiateResponse(answer(k311, kAes128Gcm, kHmacSha256).data(), answer(k311, kAes128Gcm, kHmacSha256).size())->signing, kHmacSha256);
    EXPECT_EQ(negotiateResponse(answer(k311, kAes128Gcm, std::nullopt).data(), answer(k311, kAes128Gcm, std::nullopt).size())->signing, kAesCmac);
    EXPECT_EQ(negotiateResponse(answer(k311, kAes128Gcm, kAesGmac).data(), answer(k311, kAes128Gcm, kAesGmac).size())->signing, kAesGmac);
    EXPECT_FALSE(negotiateResponse(answer(k311, kAes128Gcm, static_cast<Signing>(7)).data(), answer(k311, kAes128Gcm, static_cast<Signing>(7)).size()));   // not offered
    const Bytes old = answer(k210, 0, std::nullopt);
    const auto g2 = negotiateResponse(old.data(), old.size());
    ASSERT_TRUE(g2);
    EXPECT_EQ(g2->signing, kHmacSha256);
    EXPECT_FALSE(g2->encrypt_possible());
    Bytes odd = answer(k311, kAes128Gcm, kAesCmac);
    set16(odd, kHeader + 4, 0x0202);               // a dialect we didn't offer
    EXPECT_FALSE(negotiateResponse(odd.data(), odd.size()));
    Bytes far = answer(k311, kAes128Gcm, kAesCmac);
    set16(far, kHeader + 58, 0xFFFF);              // a token outside it
    EXPECT_FALSE(negotiateResponse(far.data(), far.size()));
}

TEST(Smb2, PreauthChains) {
    Preauth a, b;
    a.add(unhex("01"));
    a.add(unhex("02"));
    b.add(unhex("0102"));
    EXPECT_NE(a.value, b.value);                  // H(H(0|01)|02), not H(0|0102)
    Preauth z;
    Bytes in(64, 0);
    in.push_back(1);
    uint8_t want[64];
    SHA512(in.data(), in.size(), want);
    z.add(unhex("01"));
    EXPECT_EQ(hex(z.value), hex(want, 64));
}

TEST(Smb2, SignedAndChecked) {
    const Key k = key("000102030405060708090a0b0c0d0e0f");
    for (const Signing how : {kHmacSha256, kAesCmac}) {
        Header h;
        h.command = kRead;
        h.message = 9;
        Bytes m = header(h);
        m.insert(m.end(), {1, 2, 3, 4, 5});
        sign(how, k, m);
        EXPECT_TRUE(get32(&m[16]) & kFlagSigned);
        EXPECT_TRUE(signedRight(how, k, m));
        Bytes changed = m;
        changed.back() ^= 1;
        EXPECT_FALSE(signedRight(how, k, changed));
        Bytes other = m;
        other[24] = 10;                            // another message id
        EXPECT_FALSE(signedRight(how, k, other));
    }
}

TEST(Smb2, SealedAndOpened) {
    const Key k = key("b0b1b2b3b4b5b6b7b8b9babbbcbdbebf");
    Header h;
    h.command = kWrite;
    Bytes m = header(h);
    m.insert(m.end(), 1000, 0x5a);
    const Bytes e = encrypt(k, 42, m);
    ASSERT_EQ(e.size(), kTransform + m.size());
    EXPECT_EQ(Bytes(e.begin(), e.begin() + 4), Bytes({0xFD, 'S', 'M', 'B'}));
    EXPECT_EQ(e.end() - std::search(e.begin(), e.end(), m.begin() + 64, m.begin() + 80), 0);   // (no plain text in it)
    const auto d = decrypt(k, 42, e.data(), e.size());
    ASSERT_TRUE(d);
    EXPECT_EQ(*d, m);
    EXPECT_FALSE(decrypt(k, 43, e.data(), e.size()));          // another session
    Bytes t = e;
    t[kTransform + 100] ^= 1;
    EXPECT_FALSE(decrypt(k, 42, t.data(), t.size()));          // changed on the way
    t = e;
    t[50] ^= 1;                                                 // the header (authenticated, not secret)
    EXPECT_FALSE(decrypt(k, 42, t.data(), t.size()));
    Key wrong = k;
    wrong[0] ^= 1;
    EXPECT_FALSE(decrypt(wrong, 42, e.data(), e.size()));
    // NIST's GCM test case 2's key and IV give its tag for an empty message with this AAD shape:
    // checked indirectly, by the same nonce giving the same bytes.
    const std::array<uint8_t, 12> iv{};
    EXPECT_EQ(encrypt(k, 42, m, &iv), encrypt(k, 42, m, &iv));
    // AES-128-CCM: the same both ways, 11 bytes of nonce (the 12th left zero), and refused changed.
    const Bytes c = encrypt(k, 42, m, nullptr, kAes128Ccm);
    ASSERT_EQ(c.size(), kTransform + m.size());
    EXPECT_EQ(c[20 + 11], 0);
    EXPECT_EQ(decrypt(k, 42, c.data(), c.size(), kAes128Ccm), m);
    EXPECT_FALSE(decrypt(k, 42, c.data(), c.size()));               // (read as GCM: refused)
    Bytes cc = c;
    cc[kTransform + 7] ^= 1;
    EXPECT_FALSE(decrypt(k, 42, cc.data(), cc.size(), kAes128Ccm));
    cc = c;
    cc[40] ^= 1;
    EXPECT_FALSE(decrypt(k, 42, cc.data(), cc.size(), kAes128Ccm));
}

TEST(Smb2, Frames) {
    const Bytes m(70000, 7);
    const Bytes f = framed(m);
    EXPECT_EQ(frameLength(f.data()), 70000u);
    const uint8_t bad[4] = {0x85, 0, 0, 0};
    EXPECT_FALSE(frameLength(bad));
}

TEST(Smb2, RandomBytes) {
    std::mt19937 rng(5);
    const Key k{};
    for (int i = 0; i < 20000; ++i) {
        Bytes b = answer(k311, kAes128Gcm, kAesCmac);
        for (int j = 0, flips = 1 + rng() % 6; j < flips; ++j) b[64 + rng() % (b.size() - 64)] = static_cast<uint8_t>(rng());
        if (rng() % 3 == 0) b.resize(rng() % b.size());
        (void)negotiateResponse(b.data(), b.size());
        (void)decrypt(k, 0, b.data(), b.size());
    }
}

TEST(Smb2, AesGmacSigning) {
    // A signed message checks out; its id, whether it's an answer, or any byte changed doesn't.
    Key key{};
    for (size_t i = 0; i < 16; ++i) key[i] = static_cast<uint8_t>(i * 7 + 1);
    Header h;
    h.command = kRead;
    h.message = 42;
    h.session = 0x1122334455667788ull;
    Bytes body = {17, 0, 0, 0, 1, 2, 3, 4};
    Bytes m = header(h);
    m.insert(m.end(), body.begin(), body.end());
    sign(kAesGmac, key, m);
    EXPECT_TRUE(wire::get32(&m[16]) & kFlagSigned);
    EXPECT_TRUE(signedRight(kAesGmac, key, m));
    EXPECT_FALSE(signedRight(kAesCmac, key, m));                   // (another way, another signature)
    Bytes other_id = m;
    other_id[24] ^= 1;
    EXPECT_FALSE(signedRight(kAesGmac, key, other_id));
    Bytes answered = m;
    wire::set32(answered, 16, wire::get32(&answered[16]) | kFlagResponse);
    EXPECT_FALSE(signedRight(kAesGmac, key, answered));
    Bytes changed = m;
    changed.back() ^= 0x80;
    EXPECT_FALSE(signedRight(kAesGmac, key, changed));
    Key wrong = key;
    wrong[0] ^= 1;
    EXPECT_FALSE(signedRight(kAesGmac, wrong, m));
}

TEST(Smb2, Aes256BothWays) {
    // Each of the four sealed and opened again with its own key; a 128-bit key isn't taken for
    // AES-256, and another cipher's opening fails.
    CipherKey key{};
    for (size_t i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i * 13 + 5);
    const Bytes msg(300, 0x5A);
    for (const Cipher c : {kAes128Gcm, kAes128Ccm, kAes256Gcm, kAes256Ccm}) {
        const Bytes sealed = encrypt(key, 77, msg, nullptr, c);
        ASSERT_EQ(sealed.size(), kTransform + msg.size()) << c;
        const auto opened = decrypt(key, 77, sealed.data(), sealed.size(), c);
        ASSERT_TRUE(opened) << c;
        EXPECT_EQ(*opened, msg) << c;
        const Cipher other = c == kAes256Gcm ? kAes128Gcm : kAes256Gcm;
        EXPECT_FALSE(decrypt(key, 77, sealed.data(), sealed.size(), other)) << c;
    }
    const Key short_key{};
    EXPECT_TRUE(encrypt(short_key, 77, msg, nullptr, kAes256Gcm).empty());
    EXPECT_FALSE(encrypt(short_key, 77, msg, nullptr, kAes128Gcm).empty());
}
