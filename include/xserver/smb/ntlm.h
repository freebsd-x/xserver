#pragma once
// Signing in to another computer's shared folders with a name and password: NTLMv2 (MS-NLMP)
// inside SPNEGO (RFC 4178), for our own SMB client, written from Microsoft's published
// specification, not from Samba. MIT.
//
//   negotiate()                         → the first message, in SPNEGO, for SESSION_SETUP
//   Challenge c = readChallenge(token)  ← the server's answer (SPNEGO or bare NTLMSSP)
//   Signin s = authenticate(c, who)     → the second message, and the session's key
//
// MD4 and RC4 are written here: OpenSSL 3 keeps them only in its "legacy" provider, which isn't
// loaded by default. HMAC-MD5 is OpenSSL's (default provider).

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::smb {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 16>;

// ── MD4 (RFC 1320) ───────────────────────────────────────────────────────────────────────────────

inline Key md4(const uint8_t* data, size_t n) {
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    Bytes m(data, data + n);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    const uint64_t bits = static_cast<uint64_t>(n) * 8;
    for (int i = 0; i < 8; ++i) m.push_back(static_cast<uint8_t>(bits >> (8 * i)));
    const auto rol = [](uint32_t x, int s) { return x << s | x >> (32 - s); };
    for (size_t at = 0; at < m.size(); at += 64) {
        uint32_t x[16];
        for (int i = 0; i < 16; ++i)
            x[i] = m[at + 4 * i] | m[at + 4 * i + 1] << 8 | m[at + 4 * i + 2] << 16 | static_cast<uint32_t>(m[at + 4 * i + 3]) << 24;
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        const auto F = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); };
        const auto G = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (x & z) | (y & z); };
        const auto H = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
        static constexpr int r1[4] = {3, 7, 11, 19}, r2[4] = {3, 5, 9, 13}, r3[4] = {3, 9, 11, 15};
        static constexpr int o2[16] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15};
        static constexpr int o3[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        uint32_t* v[4] = {&a, &b, &c, &d};
        for (int i = 0; i < 16; ++i) {   // (each step works on a, d, c, b in turn)
            uint32_t& w = *v[(4 - i % 4) % 4];
            uint32_t& p = *v[(5 - i % 4) % 4];
            uint32_t& q = *v[(6 - i % 4) % 4];
            uint32_t& r = *v[(7 - i % 4) % 4];
            w = rol(w + F(p, q, r) + x[i], r1[i % 4]);
        }
        for (int i = 0; i < 16; ++i) {
            uint32_t& w = *v[(4 - i % 4) % 4];
            uint32_t& p = *v[(5 - i % 4) % 4];
            uint32_t& q = *v[(6 - i % 4) % 4];
            uint32_t& r = *v[(7 - i % 4) % 4];
            w = rol(w + G(p, q, r) + x[o2[i]] + 0x5a827999, r2[i % 4]);
        }
        for (int i = 0; i < 16; ++i) {
            uint32_t& w = *v[(4 - i % 4) % 4];
            uint32_t& p = *v[(5 - i % 4) % 4];
            uint32_t& q = *v[(6 - i % 4) % 4];
            uint32_t& r = *v[(7 - i % 4) % 4];
            w = rol(w + H(p, q, r) + x[o3[i]] + 0x6ed9eba1, r3[i % 4]);
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    Key out;
    for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (8 * (i % 4)));
    return out;
}

// ── RC4 (the session key, sent under the key both sides worked out) ──────────────────────────────

inline Bytes rc4(const uint8_t* key, size_t key_n, const uint8_t* in, size_t n) {
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = static_cast<uint8_t>(i);
    for (int i = 0, j = 0; i < 256; ++i) {
        j = (j + s[i] + key[i % key_n]) & 255;
        std::swap(s[i], s[j]);
    }
    Bytes out(n);
    for (size_t k = 0, i = 0, j = 0; k < n; ++k) {
        i = (i + 1) & 255;
        j = (j + s[i]) & 255;
        std::swap(s[i], s[j]);
        out[k] = in[k] ^ s[(s[i] + s[j]) & 255];
    }
    return out;
}

inline Key hmacMd5(const uint8_t* key, size_t key_n, const Bytes& data) {
    Key out{};
    unsigned n = 16;
    HMAC(EVP_md5(), key, static_cast<int>(key_n), data.data(), data.size(), out.data(), &n);
    return out;
}

// UTF-8 → UTF-16LE, as NTLM sends names. Letters outside the BMP become surrogate pairs.
inline Bytes utf16(std::string_view s) {
    Bytes out;
    const auto put = [&](uint32_t u) { out.push_back(static_cast<uint8_t>(u)); out.push_back(static_cast<uint8_t>(u >> 8)); };
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) { cp = c & 0x07; n = 4; }
        else if (c >= 0xE0) { cp = c & 0x0F; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
        if (i + n > s.size()) { cp = 0xFFFD; n = 1; }
        else for (size_t k = 1; k < n; ++k) cp = cp << 6 | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        i += n;
        if (cp >= 0x10000) { cp -= 0x10000; put(0xD800 | cp >> 10); put(0xDC00 | (cp & 0x3FF)); }
        else put(cp);
    }
    return out;
}

// The user's name made capital, as NTOWFv2 wants it (ASCII letters; others as typed, as
// Windows does for most names).
inline std::string upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return s;
}

inline Key ntHash(std::string_view password) {
    const Bytes p = utf16(password);
    return md4(p.data(), p.size());
}

inline Key ntowfv2(std::string_view password, std::string_view user, std::string_view domain) {
    const Key h = ntHash(password);
    return hmacMd5(h.data(), h.size(), utf16(upper(std::string(user)) + std::string(domain)));
}

// The same from the password's hash, as a server keeps it (never the password itself).
inline Key ntowfv2FromHash(const Key& nt_hash, std::string_view user, std::string_view domain) {
    return hmacMd5(nt_hash.data(), 16, utf16(upper(std::string(user)) + std::string(domain)));
}

// ── NTLMSSP messages ─────────────────────────────────────────────────────────────────────────────

enum : uint32_t {
    kUnicode = 0x00000001, kRequestTarget = 0x00000004, kSign = 0x00000010, kSeal = 0x00000020,
    kNtlm = 0x00000200, kAlwaysSign = 0x00008000, kExtendedSecurity = 0x00080000,
    kTargetInfo = 0x00800000, kVersion = 0x02000000, k128 = 0x20000000, kKeyExchange = 0x40000000,
    k56 = 0x80000000,
};
constexpr uint32_t kOurFlags = kUnicode | kRequestTarget | kSign | kSeal | kNtlm | kAlwaysSign |
                               kExtendedSecurity | kTargetInfo | k128 | kKeyExchange | k56;

enum : uint16_t { kAvEol = 0, kAvNbComputer = 1, kAvNbDomain = 2, kAvFlags = 6, kAvTimestamp = 7, kAvTargetName = 9, kAvChannelBindings = 10 };

namespace detail {
inline void le16(Bytes& b, uint16_t v) { b.push_back(static_cast<uint8_t>(v)); b.push_back(static_cast<uint8_t>(v >> 8)); }
inline void le32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
inline uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
inline uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
inline const uint8_t kSignature[8] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0};
}  // namespace detail

// Type 1, bare.
inline Bytes ntlmNegotiate() {
    Bytes b(detail::kSignature, detail::kSignature + 8);
    detail::le32(b, 1);
    detail::le32(b, kOurFlags);
    b.resize(b.size() + 16, 0);   // (no domain, no workstation)
    return b;
}

struct Challenge {
    uint32_t flags = 0;
    std::array<uint8_t, 8> server{};
    Bytes target_info;          // AV pairs, as sent
    Bytes message;              // the whole type 2, for the MIC
    std::optional<uint64_t> timestamp;   // the server's, from target info
    std::string domain;         // MsvAvNbDomainName, as a hint
};

// Type 2, bare. Nothing if it isn't one or a field points outside it.
inline std::optional<Challenge> ntlmChallenge(const uint8_t* p, size_t n) {
    using namespace detail;
    if (n < 48 || std::memcmp(p, kSignature, 8) != 0 || rd32(p + 8) != 2) return std::nullopt;
    Challenge c;
    c.flags = rd32(p + 20);
    std::memcpy(c.server.data(), p + 24, 8);
    const uint16_t ti_len = rd16(p + 40);
    const uint32_t ti_at = rd32(p + 44);
    if (ti_at > n || ti_len > n - ti_at) return std::nullopt;
    c.target_info.assign(p + ti_at, p + ti_at + ti_len);
    c.message.assign(p, p + n);
    for (size_t at = 0; at + 4 <= c.target_info.size();) {
        const uint16_t id = rd16(&c.target_info[at]), len = rd16(&c.target_info[at + 2]);
        if (at + 4 + len > c.target_info.size()) return std::nullopt;
        const uint8_t* v = c.target_info.data() + at + 4;
        if (id == kAvEol) break;
        if (id == kAvTimestamp && len == 8) {
            uint64_t t = 0;
            for (int i = 7; i >= 0; --i) t = t << 8 | v[i];
            c.timestamp = t;
        }
        if (id == kAvNbDomain)
            for (size_t i = 0; i + 1 < len; i += 2) c.domain += static_cast<char>(v[i] < 0x80 && !v[i + 1] ? v[i] : '?');
        at += 4 + len;
    }
    return c;
}

struct Who {
    std::string user, domain, password, workstation;
    std::string target;         // the service it's for, "cifs/nas": said to the server, which may check it
};

struct Signin {
    Bytes message;              // type 3, bare
    Key session_key{};          // ExportedSessionKey: what SMB's signing and sealing keys come from
};

// The NTLMv2 response (MS-NLMP 3.3.2) for `c`, at `time` (FILETIME), with the client's challenge
// `cc`. Split out so the specification's own example can be checked.
struct V2 {
    Bytes nt_response, lm_response;
    Key session_base{};
};
inline V2 ntlmv2(const Challenge& c, const Who& who, uint64_t time, const std::array<uint8_t, 8>& cc,
                 const Bytes& target_info) {
    using namespace detail;
    const Key k = ntowfv2(who.password, who.user, who.domain);
    Bytes temp = {1, 1, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 8; ++i) temp.push_back(static_cast<uint8_t>(time >> (8 * i)));
    temp.insert(temp.end(), cc.begin(), cc.end());
    le32(temp, 0);
    temp.insert(temp.end(), target_info.begin(), target_info.end());
    le32(temp, 0);
    Bytes proof_in(c.server.begin(), c.server.end());
    proof_in.insert(proof_in.end(), temp.begin(), temp.end());
    const Key proof = hmacMd5(k.data(), k.size(), proof_in);
    V2 v;
    v.nt_response.assign(proof.begin(), proof.end());
    v.nt_response.insert(v.nt_response.end(), temp.begin(), temp.end());
    v.session_base = hmacMd5(k.data(), k.size(), Bytes(proof.begin(), proof.end()));
    Bytes lm_in(c.server.begin(), c.server.end());
    lm_in.insert(lm_in.end(), cc.begin(), cc.end());
    const Key lm = hmacMd5(k.data(), k.size(), lm_in);
    v.lm_response.assign(lm.begin(), lm.end());
    v.lm_response.insert(v.lm_response.end(), cc.begin(), cc.end());
    return v;
}

// Type 3. `negotiate` is the type 1 that was sent (for the MIC). `time`, `cc` and `random_key`
// are made here unless given (the tests give them).
inline Signin ntlmAuthenticate(const Challenge& c, const Who& who, const Bytes& negotiate,
                               std::optional<uint64_t> time = std::nullopt,
                               std::optional<std::array<uint8_t, 8>> cc = std::nullopt,
                               std::optional<Key> random_key = std::nullopt) {
    using namespace detail;
    std::array<uint8_t, 8> client{};
    if (cc) client = *cc; else RAND_bytes(client.data(), 8);
    Key exported{};
    if (random_key) exported = *random_key; else RAND_bytes(exported.data(), 16);
    // With the server's time: say a MIC follows (MsvAvFlags 2), and send no LM response.
    Bytes ti;
    bool flags_said = false;
    for (size_t at = 0; at + 4 <= c.target_info.size();) {
        const uint16_t id = rd16(&c.target_info[at]), len = rd16(&c.target_info[at + 2]);
        if (id == kAvEol) break;
        if (id == kAvFlags && len == 4 && c.timestamp) {
            le16(ti, kAvFlags); le16(ti, 4); le32(ti, rd32(c.target_info.data() + at + 4) | 2);
            flags_said = true;
        } else ti.insert(ti.end(), c.target_info.begin() + at, c.target_info.begin() + at + 4 + len);
        at += 4 + len;
    }
    if (c.timestamp && !flags_said) { le16(ti, kAvFlags); le16(ti, 4); le32(ti, 2); }
    // As Windows' own clients send them (MS-NLMP 3.1.5.1.2): no channel to bind to (16 zeros, on
    // plain TCP), and the service the sign-in is meant for, so it can't be taken elsewhere.
    if (c.timestamp) {
        le16(ti, kAvChannelBindings); le16(ti, 16); ti.insert(ti.end(), 16, 0);
        if (!who.target.empty()) {
            const Bytes t = utf16(who.target);
            le16(ti, kAvTargetName); le16(ti, static_cast<uint16_t>(t.size())); ti.insert(ti.end(), t.begin(), t.end());
        }
    }
    le16(ti, kAvEol); le16(ti, 0);
    const uint64_t when = time ? *time : c.timestamp.value_or(0);
    V2 v = ntlmv2(c, who, when, client, ti);
    if (c.timestamp) v.lm_response.assign(24, 0);
    Bytes enc_key;
    Key session = v.session_base;
    if (c.flags & kKeyExchange) {
        enc_key = rc4(v.session_base.data(), 16, exported.data(), 16);
        session = exported;
    }
    const Bytes domain = utf16(who.domain), user = utf16(who.user), ws = utf16(who.workstation);
    const uint32_t flags = kOurFlags & (c.flags | kUnicode);
    const bool mic = c.timestamp.has_value();
    const uint32_t header = 64 + 8 + (mic ? 16 : 0);
    Bytes b(kSignature, kSignature + 8);
    le32(b, 3);
    uint32_t at = header;
    const auto field = [&](const Bytes& f) { le16(b, static_cast<uint16_t>(f.size())); le16(b, static_cast<uint16_t>(f.size())); le32(b, at); at += static_cast<uint32_t>(f.size()); };
    field(v.lm_response);
    field(v.nt_response);
    field(domain);
    field(user);
    field(ws);
    field(enc_key);
    le32(b, flags);
    b.insert(b.end(), {10, 0, 0x5d, 0x58, 0, 0, 0, 15});   // (version: 10.0.22621, NTLM 15)
    const size_t mic_at = b.size();
    if (mic) b.resize(b.size() + 16, 0);
    for (const Bytes* f : std::initializer_list<const Bytes*>{&v.lm_response, &v.nt_response, &domain, &user, &ws, &enc_key}) b.insert(b.end(), f->begin(), f->end());
    if (mic) {
        Bytes all = negotiate;
        all.insert(all.end(), c.message.begin(), c.message.end());
        all.insert(all.end(), b.begin(), b.end());
        const Key m = hmacMd5(session.data(), 16, all);
        std::memcpy(&b[mic_at], m.data(), 16);
    }
    return {b, session};
}

// ── SPNEGO (RFC 4178): just what SMB's SESSION_SETUP carries ─────────────────────────────────────

namespace detail {
inline void derLen(Bytes& b, size_t n) {
    if (n < 0x80) { b.push_back(static_cast<uint8_t>(n)); return; }
    uint8_t tmp[8]; int k = 0;
    while (n) { tmp[k++] = static_cast<uint8_t>(n); n >>= 8; }
    b.push_back(static_cast<uint8_t>(0x80 | k));
    while (k) b.push_back(tmp[--k]);
}
inline Bytes der(uint8_t tag, const Bytes& in) { Bytes b{tag}; derLen(b, in.size()); b.insert(b.end(), in.begin(), in.end()); return b; }
inline const Bytes kSpnegoOid = {0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02};
inline const Bytes kNtlmOid = {0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x02, 0x02, 0x0a};

// One DER element at p (of n): its tag, and where its contents are. Nothing if it doesn't fit.
struct Tlv { uint8_t tag; const uint8_t* v; size_t n; size_t whole; };
inline std::optional<Tlv> tlv(const uint8_t* p, size_t n) {
    if (n < 2) return std::nullopt;
    size_t len = p[1], head = 2;
    if (len & 0x80) {
        const size_t k = len & 0x7F;
        if (k == 0 || k > 4 || n < 2 + k) return std::nullopt;
        len = 0;
        for (size_t i = 0; i < k; ++i) len = len << 8 | p[2 + i];
        head += k;
    }
    if (len > n - head) return std::nullopt;
    return Tlv{p[0], p + head, len, head + len};
}
}  // namespace detail

// NegTokenInit offering NTLM, with its first message.
inline Bytes spnegoInit(const Bytes& ntlm) {
    using namespace detail;
    const Bytes mechs = der(0xa0, der(0x30, kNtlmOid));
    const Bytes token = der(0xa2, der(0x04, ntlm));
    Bytes init = mechs;
    init.insert(init.end(), token.begin(), token.end());
    Bytes inner = kSpnegoOid;
    const Bytes neg = der(0xa0, der(0x30, init));
    inner.insert(inner.end(), neg.begin(), neg.end());
    return der(0x60, inner);
}

// NegTokenResp with the next message, and the mechListMIC when there is one.
inline Bytes spnegoResponse(const Bytes& ntlm, const Bytes& mic = {}) {
    using namespace detail;
    Bytes inner = der(0xa2, der(0x04, ntlm));
    if (!mic.empty()) { const Bytes m = der(0xa3, der(0x04, mic)); inner.insert(inner.end(), m.begin(), m.end()); }
    return der(0xa1, der(0x30, inner));
}

// The mechanism list exactly as spnegoInit sent it (a SEQUENCE of NTLM's OID).
inline Bytes spnegoMechList() { using namespace detail; return der(0x30, kNtlmOid); }

// NTLM's signature of a message (MS-NLMP 3.4.4.2: extended session security, with key exchange),
// the client's first (sequence 0): what SPNEGO's mechListMIC is, over the mechanism list.
inline Bytes ntlmSign(const Key& exported, const Bytes& message, uint32_t seq = 0, bool from_client = true) {
    const auto derive = [&](const char* magic) {
        Bytes in(exported.begin(), exported.end());
        in.insert(in.end(), magic, magic + std::strlen(magic) + 1);   // (its NUL too)
        Key k{};
        unsigned n = 16;
        EVP_Digest(in.data(), in.size(), k.data(), &n, EVP_md5(), nullptr);
        return k;
    };
    const Key sign_key = derive(from_client ? "session key to client-to-server signing key magic constant"
                                            : "session key to server-to-client signing key magic constant");
    const Key seal_key = derive(from_client ? "session key to client-to-server sealing key magic constant"
                                            : "session key to server-to-client sealing key magic constant");
    Bytes in;
    for (int i = 0; i < 4; ++i) in.push_back(static_cast<uint8_t>(seq >> (8 * i)));
    in.insert(in.end(), message.begin(), message.end());
    const Key h = hmacMd5(sign_key.data(), 16, in);
    const Bytes checksum = rc4(seal_key.data(), 16, h.data(), 8);   // (the sealing stream's first 8 bytes)
    Bytes out = {1, 0, 0, 0};
    out.insert(out.end(), checksum.begin(), checksum.end());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(seq >> (8 * i)));
    return out;
}

// The NTLM message inside a server's SPNEGO answer (NegTokenResp's responseToken), or the
// bytes themselves if they're NTLMSSP already. `accepted` says negState 0 (accept-completed).
struct FromServer { Bytes ntlm; std::optional<int> state; Bytes mic; };
inline std::optional<FromServer> spnegoRead(const uint8_t* p, size_t n) {
    using namespace detail;
    if (n >= 8 && std::memcmp(p, kSignature, 8) == 0) return FromServer{Bytes(p, p + n), std::nullopt, {}};
    auto outer = tlv(p, n);
    if (!outer || outer->tag != 0xa1) return std::nullopt;
    auto seq = tlv(outer->v, outer->n);
    if (!seq || seq->tag != 0x30) return std::nullopt;
    FromServer out;
    for (size_t at = 0; at < seq->n;) {
        auto f = tlv(seq->v + at, seq->n - at);
        if (!f) return std::nullopt;
        auto inner = tlv(f->v, f->n);
        if (f->tag == 0xa0 && inner && inner->tag == 0x0a && inner->n == 1) out.state = inner->v[0];
        if (f->tag == 0xa2 && inner && inner->tag == 0x04) out.ntlm.assign(inner->v, inner->v + inner->n);
        if (f->tag == 0xa3 && inner && inner->tag == 0x04) out.mic.assign(inner->v, inner->v + inner->n);
        at += f->whole;
    }
    return out;
}

// A client's first SPNEGO token (NegTokenInit, RFC 4178 4.2.1): its NTLM message, and the
// mechanism list exactly as sent (what the mechListMIC is over). Bare NTLMSSP is taken too.
struct FromClient { Bytes ntlm, mechs; bool ntlm_offered = false; };
inline std::optional<FromClient> spnegoInitRead(const uint8_t* p, size_t n) {
    using namespace detail;
    if (n >= 8 && std::memcmp(p, kSignature, 8) == 0) return FromClient{Bytes(p, p + n), {}, true};
    auto app = tlv(p, n);
    if (!app || app->tag != 0x60) return std::nullopt;
    auto oid = tlv(app->v, app->n);
    if (!oid || oid->tag != 0x06) return std::nullopt;
    auto init = tlv(app->v + oid->whole, app->n - oid->whole);
    if (!init || init->tag != 0xa0) return std::nullopt;
    auto seq = tlv(init->v, init->n);
    if (!seq || seq->tag != 0x30) return std::nullopt;
    FromClient out;
    for (size_t at = 0; at < seq->n;) {
        auto f = tlv(seq->v + at, seq->n - at);
        if (!f) return std::nullopt;
        auto inner = tlv(f->v, f->n);
        if (f->tag == 0xa0 && inner && inner->tag == 0x30) {
            out.mechs.assign(f->v, f->v + inner->whole);
            for (size_t m = 0; m < inner->n;) {
                auto o = tlv(inner->v + m, inner->n - m);
                if (!o) return std::nullopt;
                if (o->whole == kNtlmOid.size() && std::memcmp(inner->v + m, kNtlmOid.data(), o->whole) == 0) out.ntlm_offered = true;
                m += o->whole;
            }
        }
        if (f->tag == 0xa2 && inner && inner->tag == 0x04) out.ntlm.assign(inner->v, inner->v + inner->n);
        at += f->whole;
    }
    return out;
}

// What a server says back: NegTokenResp with negState, NTLM as the mechanism chosen (first
// time), its token, and its mechListMIC.
inline Bytes spnegoServerResponse(int state, const Bytes& ntlm, bool say_mech, const Bytes& mic = {}) {
    using namespace detail;
    Bytes inner = der(0xa0, Bytes{0x0a, 0x01, static_cast<uint8_t>(state)});
    const auto add = [&](const Bytes& b) { inner.insert(inner.end(), b.begin(), b.end()); };
    if (say_mech) add(der(0xa1, kNtlmOid));
    if (!ntlm.empty()) add(der(0xa2, der(0x04, ntlm)));
    if (!mic.empty()) add(der(0xa3, der(0x04, mic)));
    return der(0xa1, der(0x30, inner));
}

// The hint a server gives in NEGOTIATE: SPNEGO, offering NTLM (NegTokenInit, no token).
inline Bytes spnegoHint() {
    using namespace detail;
    Bytes inner = kSpnegoOid;
    const Bytes neg = der(0xa0, der(0x30, der(0xa0, der(0x30, kNtlmOid))));
    inner.insert(inner.end(), neg.begin(), neg.end());
    return der(0x60, inner);
}

}  // namespace fbx::xserver::smb
