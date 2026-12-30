#pragma once
// SMB 2 and 3's messages for our own client (MS-SMB2, written from Microsoft's published
// specification, not from Samba). MIT. What's here is the frame every request travels in:
//
//   the header, written and read;
//   NEGOTIATE (2.1, 3.0, 3.0.2, 3.1.1; 3.1.1's contexts: SHA-512 pre-sign-in hash, AES-128-GCM,
//     AES-CMAC or HMAC-SHA256 signing);
//   the running hash of what's said before signing in (3.1.1);
//   the session's keys (SP800-108 counter KDF, HMAC-SHA256), as each dialect names them;
//   signing a message and checking one (HMAC-SHA256 for 2.1, AES-CMAC for 3.x, AES-GMAC for
//   3.1.1 when both sides offer it);
//   encrypting (the transform header, AES-128 or AES-256, GCM or CCM) and decrypting;
//   the 4-byte length before each message on TCP port 445.
//
// Not here (yet): compression, several channels.

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

namespace fbx::xserver::smb {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 16>;

namespace wire {
inline void put16(Bytes& b, uint16_t v) { b.push_back(static_cast<uint8_t>(v)); b.push_back(static_cast<uint8_t>(v >> 8)); }
inline void put32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
inline void put64(Bytes& b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
inline uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
inline uint32_t get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
inline uint64_t get64(const uint8_t* p) { return get32(p) | static_cast<uint64_t>(get32(p + 4)) << 32; }
inline void set16(Bytes& b, size_t at, uint16_t v) { b[at] = static_cast<uint8_t>(v); b[at + 1] = static_cast<uint8_t>(v >> 8); }
inline void set32(Bytes& b, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + i] = static_cast<uint8_t>(v >> (8 * i)); }
inline void pad8(Bytes& b) { while (b.size() % 8) b.push_back(0); }
}  // namespace wire

// ── The header (MS-SMB2 2.2.1.2, the synchronous one) ────────────────────────────────────────────

enum Command : uint16_t {
    kNegotiate = 0, kSessionSetup = 1, kLogoff = 2, kTreeConnect = 3, kTreeDisconnect = 4,
    kCreate = 5, kClose = 6, kFlush = 7, kRead = 8, kWrite = 9, kIoctl = 0xB, kEcho = 0xD,
    kQueryDirectory = 0xE, kQueryInfo = 0x10, kSetInfo = 0x11,
};
enum : uint32_t { kFlagResponse = 1, kFlagAsync = 2, kFlagSigned = 8 };
enum : uint32_t {
    kStatusOk = 0, kStatusPending = 0x00000103, kStatusMoreProcessing = 0xC0000016,
    kStatusLogonFailure = 0xC000006D, kStatusAccessDenied = 0xC0000022,
};
constexpr size_t kHeader = 64;

struct Header {
    uint16_t command = 0, credit_charge = 1, credits = 1;
    uint32_t status = 0, flags = 0, next = 0, tree = 0;
    uint64_t message = 0, session = 0, async_id = 0;
    std::array<uint8_t, 16> signature{};
};

inline Bytes header(const Header& h) {
    using namespace wire;
    Bytes b = {0xFE, 'S', 'M', 'B'};
    put16(b, 64);
    put16(b, h.credit_charge);
    put32(b, h.status);
    put16(b, h.command);
    put16(b, h.credits);
    put32(b, h.flags);
    put32(b, h.next);
    put64(b, h.message);
    if (h.flags & kFlagAsync) put64(b, h.async_id);
    else { put32(b, 0); put32(b, h.tree); }
    put64(b, h.session);
    b.insert(b.end(), h.signature.begin(), h.signature.end());
    return b;
}

inline std::optional<Header> readHeader(const uint8_t* p, size_t n) {
    using namespace wire;
    if (n < kHeader || std::memcmp(p, "\xFESMB", 4) != 0 || get16(p + 4) != 64) return std::nullopt;
    Header h;
    h.credit_charge = get16(p + 6);
    h.status = get32(p + 8);
    h.command = get16(p + 12);
    h.credits = get16(p + 14);
    h.flags = get32(p + 16);
    h.next = get32(p + 20);
    h.message = get64(p + 24);
    if (h.flags & kFlagAsync) h.async_id = get64(p + 32);
    else h.tree = get32(p + 36);
    h.session = get64(p + 40);
    std::memcpy(h.signature.data(), p + 48, 16);
    return h;
}

// ── NEGOTIATE (2.2.3, 2.2.4) ─────────────────────────────────────────────────────────────────────

enum Dialect : uint16_t { k210 = 0x0210, k300 = 0x0300, k302 = 0x0302, k311 = 0x0311 };
enum : uint16_t { kSigningEnabled = 1, kSigningRequired = 2 };
enum : uint32_t { kCapLeasing = 0x02, kCapLargeMtu = 0x04, kCapEncryption = 0x40 };
enum : uint16_t { kCtxPreauth = 1, kCtxEncryption = 2, kCtxSigning = 8 };
enum : uint16_t { kSha512 = 1 };
enum Cipher : uint16_t { kNoCipher = 0, kAes128Ccm = 1, kAes128Gcm = 2, kAes256Ccm = 3, kAes256Gcm = 4 };
inline bool is256(Cipher c) { return c == kAes256Ccm || c == kAes256Gcm; }
inline bool isCcm(Cipher c) { return c == kAes128Ccm || c == kAes256Ccm; }
inline bool knownCipher(uint16_t c) { return c >= kAes128Ccm && c <= kAes256Gcm; }
enum Signing : uint16_t { kHmacSha256 = 0, kAesCmac = 1, kAesGmac = 2 };

struct Offer {
    std::array<uint8_t, 16> client_guid{};
    std::array<uint8_t, 32> salt{};
};

inline Bytes negotiateRequest(const Offer& o) {
    using namespace wire;
    static constexpr uint16_t dialects[] = {k210, k300, k302, k311};
    Bytes b;
    put16(b, 36);
    put16(b, 4);
    put16(b, kSigningEnabled);
    put16(b, 0);
    put32(b, kCapLargeMtu | kCapEncryption);
    b.insert(b.end(), o.client_guid.begin(), o.client_guid.end());
    const size_t ctx_offset_at = b.size();
    put32(b, 0);   // (NegotiateContextOffset, filled in below)
    put16(b, 3);
    put16(b, 0);
    for (const uint16_t d : dialects) put16(b, d);
    // Contexts start 8-aligned from the header's start (which is 64 bytes: aligned).
    pad8(b);
    set32(b, ctx_offset_at, static_cast<uint32_t>(kHeader + b.size()));
    const auto context = [&](uint16_t type, const Bytes& data, bool last) {
        put16(b, type);
        put16(b, static_cast<uint16_t>(data.size()));
        put32(b, 0);
        b.insert(b.end(), data.begin(), data.end());
        if (!last) pad8(b);
    };
    Bytes pre;
    put16(pre, 1); put16(pre, 32); put16(pre, kSha512);
    pre.insert(pre.end(), o.salt.begin(), o.salt.end());
    context(kCtxPreauth, pre, false);
    Bytes enc;
    put16(enc, 4); put16(enc, kAes128Gcm); put16(enc, kAes128Ccm); put16(enc, kAes256Gcm); put16(enc, kAes256Ccm);
    context(kCtxEncryption, enc, false);
    Bytes sig;
    put16(sig, 3); put16(sig, kAesGmac); put16(sig, kAesCmac); put16(sig, kHmacSha256);
    context(kCtxSigning, sig, true);
    return b;
}

struct Agreed {
    uint16_t dialect = 0, security_mode = 0;
    uint32_t capabilities = 0, max_transact = 0, max_read = 0, max_write = 0;
    std::array<uint8_t, 16> server_guid{};
    Bytes security;               // the server's first SPNEGO token (its mechanisms)
    Cipher cipher = kNoCipher;
    Signing signing = kHmacSha256;
    bool encrypt_possible() const { return knownCipher(cipher); }
    bool signing_required() const { return security_mode & kSigningRequired; }
};

// The NEGOTIATE response, whole (header included). Nothing if it isn't one, says a dialect we
// didn't offer, or points outside itself.
inline std::optional<Agreed> negotiateResponse(const uint8_t* p, size_t n) {
    using namespace wire;
    const auto h = readHeader(p, n);
    if (!h || h->command != kNegotiate || !(h->flags & kFlagResponse) || h->status != kStatusOk) return std::nullopt;
    if (n < kHeader + 64) return std::nullopt;
    const uint8_t* r = p + kHeader;
    if (get16(r) != 65) return std::nullopt;
    Agreed a;
    a.security_mode = get16(r + 2);
    a.dialect = get16(r + 4);
    if (a.dialect != k210 && a.dialect != k300 && a.dialect != k302 && a.dialect != k311) return std::nullopt;
    const uint16_t ctx_count = get16(r + 6);
    std::memcpy(a.server_guid.data(), r + 8, 16);
    a.capabilities = get32(r + 24);
    a.max_transact = get32(r + 28);
    a.max_read = get32(r + 32);
    a.max_write = get32(r + 36);
    const uint16_t sec_at = get16(r + 56), sec_len = get16(r + 58);
    if (sec_len) {
        if (sec_at > n || sec_len > n - sec_at) return std::nullopt;
        a.security.assign(p + sec_at, p + sec_at + sec_len);
    }
    if (a.dialect == k300 || a.dialect == k302) {
        a.signing = kAesCmac;
        // (3.0's cipher is AES-128-CCM.)
        a.cipher = (a.capabilities & kCapEncryption) ? kAes128Ccm : kNoCipher;
    }
    if (a.dialect == k311) {
        a.signing = kAesCmac;   // (if the server sends no signing context, 3.1.1 means AES-CMAC)
        size_t at = get32(r + 60);
        bool hash_ok = false;
        for (uint16_t i = 0; i < ctx_count; ++i) {
            if (at + 8 > n) return std::nullopt;
            const uint16_t type = get16(p + at), len = get16(p + at + 2);
            if (len > n - at - 8) return std::nullopt;
            const uint8_t* d = p + at + 8;
            if (type == kCtxPreauth && len >= 6 && get16(d) == 1 && get16(d + 4) == kSha512) hash_ok = true;
            if (type == kCtxEncryption && len >= 4 && get16(d) == 1) {
                const uint16_t c = get16(d + 2);
                a.cipher = knownCipher(c) ? static_cast<Cipher>(c) : kNoCipher;
            }
            if (type == kCtxSigning && len >= 4 && get16(d) == 1) {
                const uint16_t s = get16(d + 2);
                if (s != kAesGmac && s != kAesCmac && s != kHmacSha256) return std::nullopt;   // (not what we offered)
                a.signing = static_cast<Signing>(s);
            }
            at += 8 + len;
            at = (at + 7) & ~size_t{7};
        }
        if (!hash_ok) return std::nullopt;   // (3.1.1 must say SHA-512)
    }
    return a;
}

// ── The hash of what's said before signing in (3.1.1, 3.2.5.2) ───────────────────────────────────

struct Preauth {
    std::array<uint8_t, 64> value{};
    void add(const uint8_t* msg, size_t n) {
        Bytes in(value.begin(), value.end());
        in.insert(in.end(), msg, msg + n);
        SHA512(in.data(), in.size(), value.data());
    }
    void add(const Bytes& m) { add(m.data(), m.size()); }
};

// ── Keys (3.1.4.2: SP800-108, counter mode, HMAC-SHA256, 128 bits out) ───────────────────────────

// A cipher's key: 16 bytes for AES-128, all 32 for AES-256.
using CipherKey = std::array<uint8_t, 32>;

// SP800-108 in counter mode, one round of HMAC-SHA256: `bits` (128 or 256) of it.
inline CipherKey kdfBits(const Key& ki, std::string_view label_with_nul, const uint8_t* context, size_t context_n, unsigned bits) {
    Bytes in = {0, 0, 0, 1};
    in.insert(in.end(), label_with_nul.begin(), label_with_nul.end());
    in.push_back(0);
    in.insert(in.end(), context, context + context_n);
    in.insert(in.end(), {0, 0, static_cast<uint8_t>(bits >> 8), static_cast<uint8_t>(bits)});
    CipherKey out{};
    unsigned n = 32;
    HMAC(EVP_sha256(), ki.data(), 16, in.data(), in.size(), out.data(), &n);
    if (bits == 128) std::fill(out.begin() + 16, out.end(), 0);
    return out;
}
inline Key kdf(const Key& ki, std::string_view label_with_nul, const uint8_t* context, size_t context_n) {
    const CipherKey w = kdfBits(ki, label_with_nul, context, context_n, 128);
    Key k;
    std::memcpy(k.data(), w.data(), 16);
    return k;
}

struct SessionKeys {
    Key signing{};
    CipherKey encrypt{}, decrypt{};   // (encrypt: what the client sends; decrypt: what the server sends)
};

// (AES-256's keys are 256 bits from the same session key: NTLM's whole key is its 16 bytes.)
inline SessionKeys sessionKeys(uint16_t dialect, const Key& session_key, const Preauth& pre, Cipher cipher = kNoCipher) {
    using namespace std::string_view_literals;
    SessionKeys k;
    if (dialect == k210) { k.signing = session_key; return k; }
    if (dialect == k311) {
        const uint8_t* c = pre.value.data();
        k.signing = kdf(session_key, "SMBSigningKey\0"sv, c, 64);
        const unsigned bits = is256(cipher) ? 256 : 128;
        k.encrypt = kdfBits(session_key, "SMBC2SCipherKey\0"sv, c, 64, bits);
        k.decrypt = kdfBits(session_key, "SMBS2CCipherKey\0"sv, c, 64, bits);
        return k;
    }
    const auto ctx = [](std::string_view s) { return reinterpret_cast<const uint8_t*>(s.data()); };
    k.signing = kdf(session_key, "SMB2AESCMAC\0"sv, ctx("SmbSign\0"sv), 8);
    k.encrypt = kdfBits(session_key, "SMB2AESCCM\0"sv, ctx("ServerIn \0"sv), 10, 128);
    k.decrypt = kdfBits(session_key, "SMB2AESCCM\0"sv, ctx("ServerOut\0"sv), 10, 128);
    return k;
}

// ── Signing (3.1.4.1) ────────────────────────────────────────────────────────────────────────────

inline Key aesCmac(const Key& key, const uint8_t* data, size_t n) {
    Key out{};
    EVP_MAC* mac = EVP_MAC_fetch(nullptr, "CMAC", nullptr);
    EVP_MAC_CTX* ctx = mac ? EVP_MAC_CTX_new(mac) : nullptr;
    char cipher[] = "AES-128-CBC";
    OSSL_PARAM params[] = {OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_CIPHER, cipher, 0), OSSL_PARAM_construct_end()};
    size_t len = 0;
    if (ctx && EVP_MAC_init(ctx, key.data(), 16, params) && EVP_MAC_update(ctx, data, n))
        EVP_MAC_final(ctx, out.data(), &len, 16);
    EVP_MAC_CTX_free(ctx);
    EVP_MAC_free(mac);
    return out;
}

// AES-GMAC (3.1.4.1): AES-128-GCM over nothing, with the whole message as what's authenticated;
// the tag is the signature. The nonce: the message's id, then whether it's an answer (bit 0) and
// whether it's a CANCEL (bit 1).
inline Key aesGmac(const Key& key, const Bytes& msg) {
    Key out{};
    uint8_t nonce[12] = {};
    std::memcpy(nonce, &msg[24], 8);                                  // (MessageId, as it's sent)
    if (wire::get32(&msg[16]) & kFlagResponse) nonce[8] |= 1;
    if (wire::get16(&msg[12]) == 0x0C) nonce[8] |= 2;                 // (CANCEL)
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int len = 0;
    if (c && EVP_EncryptInit_ex(c, EVP_aes_128_gcm(), nullptr, nullptr, nullptr) &&
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) &&
        EVP_EncryptInit_ex(c, nullptr, nullptr, key.data(), nonce) &&
        EVP_EncryptUpdate(c, nullptr, &len, msg.data(), static_cast<int>(msg.size())) &&
        EVP_EncryptFinal_ex(c, nullptr, &len))
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, out.data());
    EVP_CIPHER_CTX_free(c);
    return out;
}

// The signature of a whole message (header first), its own 16 bytes taken as zero.
inline Key signatureOf(Signing how, const Key& key, Bytes msg) {
    if (msg.size() < kHeader) return {};
    std::fill(msg.begin() + 48, msg.begin() + 64, 0);
    if (how == kAesCmac) return aesCmac(key, msg.data(), msg.size());
    if (how == kAesGmac) return aesGmac(key, msg);
    uint8_t out[32];
    unsigned n = 32;
    HMAC(EVP_sha256(), key.data(), 16, msg.data(), msg.size(), out, &n);
    Key k;
    std::memcpy(k.data(), out, 16);
    return k;
}

inline void sign(Signing how, const Key& key, Bytes& msg) {
    if (msg.size() < kHeader) return;
    wire::set32(msg, 16, wire::get32(&msg[16]) | kFlagSigned);
    const Key s = signatureOf(how, key, msg);
    std::memcpy(&msg[48], s.data(), 16);
}

inline bool signedRight(Signing how, const Key& key, const Bytes& msg) {
    if (msg.size() < kHeader) return false;
    const Key s = signatureOf(how, key, msg);
    return CRYPTO_memcmp(s.data(), &msg[48], 16) == 0;
}

// ── Encryption (2.2.41, 3.1.4.3): the transform header, AES-128 or AES-256 ───────────────────────

inline const EVP_CIPHER* evpOf(Cipher c) {
    switch (c) {
    case kAes128Ccm: return EVP_aes_128_ccm();
    case kAes256Ccm: return EVP_aes_256_ccm();
    case kAes256Gcm: return EVP_aes_256_gcm();
    default: return EVP_aes_128_gcm();
    }
}
// A key of 16 bytes is AES-128's alone (tests give them so); 32, either.
template <size_t N>
inline const uint8_t* keyFor(const std::array<uint8_t, N>& key, Cipher c) {
    static_assert(N == 16 || N == 32);
    return N == 16 && is256(c) ? nullptr : key.data();
}

constexpr size_t kTransform = 52;

// One message sealed for `session` with `cipher` (AES-128-GCM, 12 bytes of nonce, or AES-128-CCM,
// 11); `nonce` given only by tests (else random).
template <size_t N>
inline Bytes encrypt(const std::array<uint8_t, N>& key_in, uint64_t session, const Bytes& msg, const std::array<uint8_t, 12>* nonce = nullptr,
                     Cipher cipher = kAes128Gcm) {
    using namespace wire;
    const uint8_t* key = keyFor(key_in, cipher);
    if (!key) return {};
    const bool ccm = isCcm(cipher);
    const int iv_len = ccm ? 11 : 12;
    Bytes t = {0xFD, 'S', 'M', 'B'};
    t.resize(20, 0);   // (the signature: the tag, written below)
    std::array<uint8_t, 16> iv{};
    if (nonce) std::copy(nonce->begin(), nonce->begin() + iv_len, iv.begin()); else RAND_bytes(iv.data(), iv_len);
    t.insert(t.end(), iv.begin(), iv.end());   // (the nonce field is 16 bytes: the rest stays zero)
    put32(t, static_cast<uint32_t>(msg.size()));
    put16(t, 0);
    put16(t, 1);               // Flags: encrypted
    put64(t, session);
    Bytes out = t;
    out.resize(kTransform + msg.size());
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int len = 0;
    const int n = static_cast<int>(msg.size());
    bool ok = c && EVP_EncryptInit_ex(c, evpOf(cipher), nullptr, nullptr, nullptr) &&
              EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_IVLEN, iv_len, nullptr) &&
              (!ccm || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 16, nullptr)) &&
              EVP_EncryptInit_ex(c, nullptr, nullptr, key, iv.data()) &&
              (!ccm || EVP_EncryptUpdate(c, nullptr, &len, nullptr, n)) &&   // (CCM: the length first)
              EVP_EncryptUpdate(c, nullptr, &len, t.data() + 20, 32) &&
              EVP_EncryptUpdate(c, out.data() + kTransform, &len, msg.data(), n) &&
              EVP_EncryptFinal_ex(c, out.data() + kTransform + len, &len) &&
              EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, 16, out.data() + 4);
    EVP_CIPHER_CTX_free(c);
    if (!ok) return {};
    return out;
}

// The message inside, if the tag says it's untouched and it's for `session`.
template <size_t N>
inline std::optional<Bytes> decrypt(const std::array<uint8_t, N>& key_in, uint64_t session, const uint8_t* p, size_t n, Cipher cipher = kAes128Gcm) {
    using namespace wire;
    const uint8_t* key = keyFor(key_in, cipher);
    if (!key) return std::nullopt;
    if (n < kTransform || std::memcmp(p, "\xFDSMB", 4) != 0) return std::nullopt;
    const uint32_t size = get32(p + 36);
    if (size != n - kTransform || get16(p + 42) != 1 || get64(p + 44) != session) return std::nullopt;
    const bool ccm = isCcm(cipher);
    Bytes out(size);
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int len = 0;
    uint8_t tag[16];
    std::memcpy(tag, p + 4, 16);
    const int m = static_cast<int>(size);
    bool ok = c && EVP_DecryptInit_ex(c, evpOf(cipher), nullptr, nullptr, nullptr) &&
              EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_IVLEN, ccm ? 11 : 12, nullptr);
    if (ok && ccm) {   // (CCM: the tag before, and the tag's check is the last update's answer)
        ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 16, tag) &&
             EVP_DecryptInit_ex(c, nullptr, nullptr, key, p + 20) &&
             EVP_DecryptUpdate(c, nullptr, &len, nullptr, m) &&
             EVP_DecryptUpdate(c, nullptr, &len, p + 20, 32) &&
             EVP_DecryptUpdate(c, out.data(), &len, p + kTransform, m) > 0;
    } else if (ok) {
        ok = EVP_DecryptInit_ex(c, nullptr, nullptr, key, p + 20) &&
             EVP_DecryptUpdate(c, nullptr, &len, p + 20, 32) &&
             (size == 0 || EVP_DecryptUpdate(c, out.data(), &len, p + kTransform, m)) &&
             EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 16, tag) &&
             EVP_DecryptFinal_ex(c, out.data() + (size ? len : 0), &len) > 0;
    }
    EVP_CIPHER_CTX_free(c);
    if (!ok) return std::nullopt;
    return out;
}

// ── TCP port 445: each message after a zero byte and its length in 3 bytes ───────────────────────

inline Bytes framed(const Bytes& msg) {
    Bytes b = {0, static_cast<uint8_t>(msg.size() >> 16), static_cast<uint8_t>(msg.size() >> 8), static_cast<uint8_t>(msg.size())};
    b.insert(b.end(), msg.begin(), msg.end());
    return b;
}
// The length a frame's 4 bytes say; nothing if they aren't a frame's.
inline std::optional<size_t> frameLength(const uint8_t p[4]) {
    if (p[0] != 0) return std::nullopt;
    return static_cast<size_t>(p[1]) << 16 | p[2] << 8 | p[3];
}

}  // namespace fbx::xserver::smb
