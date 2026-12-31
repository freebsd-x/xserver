#pragma once
// Our own SMB 2/3 server (MIT): one connection, one shared folder of this computer, to the people
// allowed. Written from MS-SMB2, MS-NLMP, MS-SPNG, MS-FSCC, MS-SRVS and MS-RPCE, on the same code
// as our client; not from Samba.
//
//   Server s(fd, {"Photos", dir_fd, writable}, {{"anna", ntHash("password")}});
//   s.run();    // until the other side goes
//
// Signing in is NTLMv2 inside SPNEGO, checked against the password's hash (never the password).
// Everything after it is signed, and sealed (AES-128-GCM or -CCM) wherever the client can: it's
// required, not offered. No SMB 1. A guest (no account: anonymous, or a name nobody here has)
// only if allowGuest(): never signed or sealed, as there's no key; it opens only the folders
// marked for guests, which are read-only and for everyone. A known name with a wrong password
// is refused, never let in as a guest. Paths can't leave the folder: every one is
// opened beneath its descriptor (O_RESOLVE_BENEATH), so a link inside pointing out leads nowhere,
// and the program can run in a sandbox that has only that descriptor and the socket.

#include "shared/letter_case.h"
#include "xserver/smb/ntlm.h"
#include "xserver/smb/smb2.h"
#include "xserver/smb/smb2_ops.h"
#include "xserver/smb/srvsvc.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstring>
#include <strings.h>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::smb {

struct Account { std::string user; Key nt_hash{}; };
struct ShareSpec {
    std::string name;
    int dir = -1;
    bool writable = false;
    std::vector<std::string> only;   // who may open it, by name (empty: everyone who can sign in)
    bool guest = false;              // a guest may open it too (only if read-only and for everyone)
    [[nodiscard]] bool opensForGuest() const { return guest && !writable && only.empty(); }
    [[nodiscard]] bool opens(std::string_view user) const {
        if (only.empty()) return true;
        for (const std::string& u : only) if (u.size() == user.size() && ::strncasecmp(u.c_str(), user.data(), u.size()) == 0) return true;
        return false;
    }
};

class Server {
public:
    Server(int fd, std::vector<ShareSpec> shares, std::vector<Account> accounts, std::string name = "FREEBSDX")
        : fd_(fd), shares_(std::move(shares)), accounts_(std::move(accounts)), name_(std::move(name)) {
        RAND_bytes(guid_.data(), 16);
        if (shares_.size() > kMostShares) shares_.resize(kMostShares);
    }
    Server(int fd, ShareSpec share, std::vector<Account> accounts, std::string name = "FREEBSDX")
        : Server(fd, std::vector<ShareSpec>{std::move(share)}, std::move(accounts), std::move(name)) {}
    // Guests let in (to the folders marked so). Off by default. Signing is then offered, not
    // required, in what's negotiated: a guest can't sign; everyone else is still made to.
    void allowGuest(bool on) { guest_allowed_ = on; }
    // The time limits (tests: shorter): to sign in, idle once signed in, for one message.
    void limits(std::chrono::seconds sign_in, std::chrono::seconds idle, std::chrono::seconds message) {
        sign_in_time_ = sign_in;
        idle_time_ = idle;
        message_time_ = message;
    }
    ~Server() {
        for (auto& [id, o] : opens_) if (o.fd >= 0) ::close(o.fd);
        ::explicit_bzero(&keys_, sizeof(keys_));
    }

    // Answers until the connection ends; 0, or an errno for why it was given up.
    int run() {
        Bytes m;
        while (receive(m)) {
            bool sealed = false;
            if (m.size() >= 4 && m[0] == 0xFD) {
                if (!signed_in_ || guest_) return EPROTO;   // (a guest has no key to seal with)
                const auto d = decrypt(keys_.encrypt, session_, m.data(), m.size(), cipher_);   // (the client's sending key)
                if (!d) return EACCES;
                m = std::move(*d);
                sealed = true;
            }
            if (m.size() < kHeader || std::memcmp(m.data(), "\xFESMB", 4) != 0) return EPROTO;   // (no SMB 1)
            if (!compound(m, sealed)) return EPROTO;
            if (give_up_) return EAUTH;   // (too many wrong passwords: the listener counts it)
        }
        return 0;
    }

private:
    // ── one message from the client, which may hold several (2.2.1: NextCommand) ─────────────────

    struct Out { uint32_t status = kStatusOk; Bytes body; uint32_t tree = 0; bool none = false; };

    bool compound(const Bytes& m, bool sealed) {
        std::vector<Bytes> answers;
        FileId last{~0ull, ~0ull};
        for (size_t at = 0; at < m.size();) {
            const auto h = readHeader(m.data() + at, m.size() - at);
            if (!h) return false;
            const size_t end = h->next ? at + h->next : m.size();
            if (end > m.size() || end < at + kHeader) return false;
            Bytes one(m.begin() + at, m.begin() + end);
            // After signing in: signed, or inside a sealed message, or it's refused.
            Out o;
            if (signed_in_ && !guest_ && !sealed && h->command != kNegotiate &&
                (!(h->flags & kFlagSigned) || !signedRight(signing_, keys_.signing, one))) o.status = kStatusAccessDenied;
            else if (seal_ && !sealed && signed_in_ && h->command != kSessionSetup && h->command != kNegotiate) o.status = kStatusAccessDenied;
            else {
                current_related_ = (h->flags & 4) != 0;
                last_file_ = last;
                o = handle(*h, one);
            }
            if (h->command == kCreate && o.status == kStatusOk && o.body.size() >= 80)
                last = {wire::get64(&o.body[64]), wire::get64(&o.body[72])};
            if (!o.none) {
                answers.push_back(answer(*h, o));
                // 3.1.1's hash of the sign-in takes our answers as sent, all but the last one.
                if (dialect_ == k311 && (h->command == kNegotiate || (h->command == kSessionSetup && o.status == kStatusMoreProcessing)))
                    pre_.add(answers.back());
            }
            if (!h->next) break;
            at = end;
        }
        if (answers.empty()) return true;
        // Joined again, each but the last made a multiple of 8 and pointing on, then signed.
        Bytes all;
        for (size_t i = 0; i < answers.size(); ++i) {
            Bytes& a = answers[i];
            if (i + 1 < answers.size()) {
                while (a.size() % 8) a.push_back(0);
                wire::set32(a, 20, static_cast<uint32_t>(a.size()));
            }
            if (signed_in_ && !guest_ && !sealed && !(wire::get16(&a[12]) == kSessionSetup && wire::get32(&a[8]) != kStatusOk))
                sign(signing_, keys_.signing, a);
            all.insert(all.end(), a.begin(), a.end());
        }
        if (sealed) all = encrypt(keys_.decrypt, session_, all, nullptr, cipher_);   // (the client's receiving key)
        return sendAll(framed(all));
    }

    Bytes answer(const Header& asked, const Out& o) {
        Header h;
        h.command = asked.command;
        h.flags = kFlagResponse | (asked.flags & 4);
        h.status = o.status;
        h.message = asked.message;
        h.credit_charge = asked.credit_charge;
        h.credits = static_cast<uint16_t>(std::clamp<int>(asked.credits, 1, 256));
        h.tree = o.tree ? o.tree : asked.tree;
        h.session = asked.command == kNegotiate ? 0 : session_ ? session_ : asked.session;
        Bytes body = o.body;
        if (o.status != kStatusOk && body.empty()) { wire::put16(body, 9); body.resize(9, 0); }
        return request(h, body);
    }

    Out fail(uint32_t status) { Out o; o.status = status; return o; }

    Out handle(const Header& h, const Bytes& m) {
        const uint8_t* r = m.data() + kHeader;
        const size_t n = m.size() - kHeader;
        if (n < 2) return fail(0xC000000D);   // (invalid parameter)
        if (h.command == kNegotiate) return negotiate(m);
        if (h.command == kSessionSetup) return sessionSetup(h, m);
        if (h.command == 0x0C) { Out o; o.none = true; return o; }   // CANCEL: nothing's pending to cancel
        if (!signed_in_ || h.session != session_) return fail(kStatusSessionDeleted);
        switch (h.command) {
        case kLogoff: { Out o; wire::put16(o.body, 4); wire::put16(o.body, 0); return o; }
        case kEcho: { Out o; wire::put16(o.body, 4); wire::put16(o.body, 0); return o; }
        case kTreeConnect: return treeConnect(m);
        default: break;
        }
        if (h.tree == kPipeTree) share_ = nullptr;
        else if (h.tree >= 1 && h.tree <= shares_.size()) share_ = &shares_[h.tree - 1];
        else return fail(0xC00000C9);   // network name deleted
        tree_ = h.tree;
        switch (h.command) {
        case kTreeDisconnect: { Out o; wire::put16(o.body, 4); wire::put16(o.body, 0); return o; }
        case kCreate: return h.tree == kPipeTree ? openPipe(m) : create(m);
        case kClose: return close(m);
        case kFlush: { if (n < 24) return fail(0xC000000D); Open* o = find(r + 8); if (!o) return fail(kFileClosed); if (o->fd >= 0 && !o->dir) (void)::fsync(o->fd); Out a; wire::put16(a.body, 4); wire::put16(a.body, 0); return a; }
        case kRead: return read(m);
        case kWrite: return write(m);
        case 0x0A: { Out o; wire::put16(o.body, 4); wire::put16(o.body, 0); return o; }   // LOCK: granted (no others share these files through us)
        case kIoctl: return ioctl(m);
        case kQueryDirectory: return queryDirectory(m);
        case 0x0F: return fail(0xC00000BB);   // CHANGE_NOTIFY: not supported (Files looks again)
        case kQueryInfo: return queryInfo(m);
        case kSetInfo: return setInfo(m);
        default: return fail(0xC0000002);     // not implemented
        }
    }

    // ── NEGOTIATE ────────────────────────────────────────────────────────────────────────────────

    Out negotiate(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 36 || get16(r) != 36) return fail(0xC000000D);
        const uint16_t count = get16(r + 2);
        if (m.size() < kHeader + 36 + 2u * count) return fail(0xC000000D);
        client_caps_ = get32(r + 8);
        std::memcpy(client_guid_.data(), r + 12, 16);
        client_mode_ = get16(r + 4);
        client_dialects_.clear();
        for (uint16_t i = 0; i < count; ++i) client_dialects_.push_back(get16(r + 36 + 2 * i));
        dialect_ = 0;
        for (const uint16_t d : {k311, k302, k300, k210})
            if (std::find(client_dialects_.begin(), client_dialects_.end(), d) != client_dialects_.end()) { dialect_ = d; break; }
        if (!dialect_) return fail(0xC00000BB);
        Cipher cipher = kNoCipher;
        bool hash_ok = dialect_ != k311;
        signing_ = dialect_ == k210 ? kHmacSha256 : kAesCmac;
        bool signing_ctx = false;
        if (dialect_ == k311) {
            size_t at = get32(r + 28);
            for (uint16_t i = 0, ctxs = get16(r + 32); i < ctxs; ++i) {
                if (at + 8 > m.size()) return fail(0xC000000D);
                const uint16_t type = get16(&m[at]), len = get16(&m[at + 2]);
                if (len > m.size() - at - 8) return fail(0xC000000D);
                const uint8_t* d = &m[at + 8];
                if (type == kCtxPreauth && len >= 6)
                    for (uint16_t k = 0, nh = get16(d); k < nh && 6u + 2 * k + 2 <= len; ++k) hash_ok = hash_ok || get16(d + 4 + 2 * k) == kSha512;
                if (type == kCtxEncryption && len >= 2) {
                    // (The first of the client's that we have: its order is its choice.)
                    cipher = kNoCipher;
                    for (uint16_t k = 0, nc = get16(d); k < nc && 2u + 2 * k + 2 <= len && cipher == kNoCipher; ++k)
                        if (knownCipher(get16(d + 2 + 2 * k))) cipher = static_cast<Cipher>(get16(d + 2 + 2 * k));
                }
                if (type == kCtxSigning && len >= 2) {
                    bool gmac = false, cmac = false;
                    for (uint16_t k = 0, ns = get16(d); k < ns && 2u + 2 * k + 2 <= len; ++k) {
                        gmac |= get16(d + 2 + 2 * k) == kAesGmac;
                        cmac |= get16(d + 2 + 2 * k) == kAesCmac;
                    }
                    signing_ = gmac ? kAesGmac : cmac ? kAesCmac : kHmacSha256;
                    signing_ctx = true;
                }
                at = (at + 8 + len + 7) & ~size_t{7};
            }
            if (!hash_ok) return fail(0xC000000D);
        } else if (dialect_ != k210 && (client_caps_ & kCapEncryption)) {
            cipher = kAes128Ccm;
        }
        cipher_ = cipher;
        pre_ = Preauth{};
        if (dialect_ == k311) pre_.add(m);
        Out o;
        Bytes& b = o.body;
        put16(b, 65);
        put16(b, guest_allowed_ ? kSigningEnabled : kSigningEnabled | kSigningRequired);
        put16(b, dialect_);
        const size_t count_at = b.size();
        put16(b, 0);
        b.insert(b.end(), guid_.begin(), guid_.end());
        uint32_t caps = kCapLargeMtu;
        if (dialect_ == k300 || dialect_ == k302) caps |= cipher_ ? kCapEncryption : 0;
        put32(b, caps);
        put32(b, kMost); put32(b, kMost); put32(b, kMost);
        put64(b, now());
        put64(b, 0);
        const Bytes hint = spnegoHint();
        put16(b, static_cast<uint16_t>(kHeader + 64));
        put16(b, static_cast<uint16_t>(hint.size()));
        const size_t ctx_at = b.size();
        put32(b, 0);
        b.insert(b.end(), hint.begin(), hint.end());
        if (dialect_ == k311) {
            uint16_t nctx = 0;
            const auto ctx = [&](uint16_t type, const Bytes& d) {
                while ((kHeader + b.size()) % 8) b.push_back(0);
                if (!nctx) set32(b, ctx_at, static_cast<uint32_t>(kHeader + b.size()));
                put16(b, type); put16(b, static_cast<uint16_t>(d.size())); put32(b, 0);
                b.insert(b.end(), d.begin(), d.end());
                ++nctx;
            };
            Bytes pre; put16(pre, 1); put16(pre, 32); put16(pre, kSha512);
            Bytes salt(32); RAND_bytes(salt.data(), 32); pre.insert(pre.end(), salt.begin(), salt.end());
            ctx(kCtxPreauth, pre);
            if (cipher_) { Bytes e; put16(e, 1); put16(e, cipher_); ctx(kCtxEncryption, e); }
            if (signing_ctx) { Bytes s; put16(s, 1); put16(s, signing_); ctx(kCtxSigning, s); }
            set16(b, count_at, nctx);
        }
        negotiated_ = true;
        return o;
    }

    // ── SESSION_SETUP: NTLMv2 checked against the password's hash ────────────────────────────────

    Out sessionSetup(const Header&, const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (!negotiated_ || m.size() < kHeader + 24) return fail(0xC000000D);
        const uint16_t at = get16(r + 12), len = get16(r + 14);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        if (signed_in_) return fail(kStatusAccessDenied);   // (one person a connection)
        if (dialect_ == k311) pre_.add(m);
        if (!challenged_) {
            const auto init = spnegoInitRead(m.data() + at, len);
            if (!init || (!init->ntlm_offered && init->mechs.size()) || init->ntlm.size() < 16 ||
                std::memcmp(init->ntlm.data(), "NTLMSSP\0\1\0\0\0", 12) != 0) return fail(kStatusLogonFailure);
            negotiate_msg_ = init->ntlm;
            mechs_ = init->mechs.empty() ? spnegoMechList() : init->mechs;
            RAND_bytes(challenge_.data(), 8);
            challenge_msg_ = challengeMessage();
            challenged_ = true;
            session_ = 0x0000400000000041ull;
            Out o;
            o.status = kStatusMoreProcessing;
            const Bytes token = spnegoServerResponse(1, challenge_msg_, true);
            put16(o.body, 9); put16(o.body, 0); put16(o.body, kHeader + 8); put16(o.body, static_cast<uint16_t>(token.size()));
            o.body.insert(o.body.end(), token.begin(), token.end());
            return o;
        }
        const auto resp = spnegoRead(m.data() + at, len);
        if (!resp || resp->ntlm.size() < 64) return fail(kStatusLogonFailure);
        Key exported{};
        const Who who = check(resp->ntlm, exported);
        if (who == Who::Nobody) return wrongPassword();
        if (who != Who::Person) {
            // A guest: no keys, nothing signed or sealed; IS_GUEST, or IS_NULL for one anonymous.
            signed_in_ = guest_ = true;
            user_.clear();
            Out o;
            const Bytes token = spnegoServerResponse(0, {}, false, {});
            put16(o.body, 9); put16(o.body, who == Who::Anonymous ? kSessionNull : kSessionGuest); put16(o.body, kHeader + 8);
            put16(o.body, static_cast<uint16_t>(token.size()));
            o.body.insert(o.body.end(), token.begin(), token.end());
            return o;
        }
        // SPNEGO's check that the list of ways offered wasn't changed, when the client sent one.
        Bytes our_mic;
        if (!resp->mic.empty()) {
            if (resp->mic != ntlmSign(exported, mechs_, 0, true)) return wrongPassword();
            our_mic = ntlmSign(exported, mechs_, 0, false);
        }
        keys_ = sessionKeys(dialect_, exported, pre_, cipher_);
        ::explicit_bzero(exported.data(), 16);
        signed_in_ = true;
        user_ = checked_user_;
        seal_ = cipher_ != kNoCipher;
        Out o;
        const Bytes token = spnegoServerResponse(0, {}, false, our_mic);
        put16(o.body, 9); put16(o.body, seal_ ? kSessionEncrypt : 0); put16(o.body, kHeader + 8); put16(o.body, static_cast<uint16_t>(token.size()));
        o.body.insert(o.body.end(), token.begin(), token.end());
        return o;
    }

    Bytes challengeMessage() {
        using namespace wire;
        Bytes ti;
        const auto av = [&](uint16_t id, const Bytes& v) { put16(ti, id); put16(ti, static_cast<uint16_t>(v.size())); ti.insert(ti.end(), v.begin(), v.end()); };
        const Bytes name = utf16(name_);
        av(kAvNbDomain, name);
        av(kAvNbComputer, name);
        av(4, name);   // MsvAvDnsDomainName
        av(3, name);   // MsvAvDnsComputerName
        Bytes t; put64(t, now()); av(kAvTimestamp, t);
        put16(ti, kAvEol); put16(ti, 0);
        const uint32_t flags = kOurFlags | kVersion | 0x00020000;   // (+ the target is a server)
        Bytes c(kSignature(), kSignature() + 8);
        put32(c, 2);
        put16(c, static_cast<uint16_t>(name.size())); put16(c, static_cast<uint16_t>(name.size())); put32(c, 56);
        put32(c, flags);
        c.insert(c.end(), challenge_.begin(), challenge_.end());
        c.insert(c.end(), 8, 0);
        put16(c, static_cast<uint16_t>(ti.size())); put16(c, static_cast<uint16_t>(ti.size())); put32(c, static_cast<uint32_t>(56 + name.size()));
        c.insert(c.end(), {10, 0, 0x5d, 0x58, 0, 0, 0, 15});
        c.insert(c.end(), name.begin(), name.end());
        c.insert(c.end(), ti.begin(), ti.end());
        return c;
    }

    static const uint8_t* kSignature() { static const uint8_t s[8] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0}; return s; }

    // The NTLMv2 answer: who, the proof, the key, the MIC. Nobody for anything not right; a guest
    // only when they're let in and have no account here (anonymous: no name, no answer).
    enum class Who { Nobody, Person, Guest, Anonymous };
    Who check(const Bytes& a, Key& exported) {
        if (!a.empty() && checkPerson(a, exported)) return Who::Person;
        if (!guest_allowed_ || a.size() < 64 || std::memcmp(a.data(), kSignature(), 8) != 0 || wire::get32(&a[8]) != 3) return Who::Nobody;
        const auto len = [&](int i) { return wire::get16(&a[12 + 8 * i]); };
        const auto field = [&](int i) -> Bytes {
            const uint16_t l = len(i);
            const uint32_t o = wire::get32(&a[16 + 8 * i]);
            return o <= a.size() && l <= a.size() - o ? Bytes(a.begin() + o, a.begin() + o + l) : Bytes{};
        };
        const Bytes user = field(3);
        const std::string name = utf8(user.data(), user.size());
        if (name.empty() && len(1) == 0 && len(0) <= 1) return Who::Anonymous;
        for (const Account& x : accounts_)
            if (::strcasecmp(x.user.c_str(), name.c_str()) == 0) return Who::Nobody;   // (theirs, with a wrong password)
        return Who::Guest;
    }

    bool checkPerson(const Bytes& a, Key& exported) {
        using namespace wire;
        if (std::memcmp(a.data(), kSignature(), 8) != 0 || get32(&a[8]) != 3) return false;
        const auto field = [&](int i, Bytes& out) {
            const uint16_t l = get16(&a[12 + 8 * i]);
            const uint32_t o = get32(&a[16 + 8 * i]);
            if (o > a.size() || l > a.size() - o) return false;
            out.assign(a.begin() + o, a.begin() + o + l);
            return true;
        };
        Bytes nt, domain, user, enc;
        if (!field(1, nt) || !field(2, domain) || !field(3, user) || !field(5, enc) || nt.size() < 48) return false;
        const uint32_t flags = get32(&a[60]);
        const std::string who = utf8(user.data(), user.size()), where = utf8(domain.data(), domain.size());
        const Account* acc = nullptr;
        for (const Account& x : accounts_) if (::strcasecmp(x.user.c_str(), who.c_str()) == 0) acc = &x;
        if (!acc) return false;
        checked_user_ = acc->user;
        const Key k = ntowfv2FromHash(acc->nt_hash, who, where);
        Bytes in(challenge_.begin(), challenge_.end());
        in.insert(in.end(), nt.begin() + 16, nt.end());
        const Key proof = hmacMd5(k.data(), 16, in);
        if (CRYPTO_memcmp(proof.data(), nt.data(), 16) != 0) return false;
        const Key base = hmacMd5(k.data(), 16, Bytes(proof.begin(), proof.end()));
        exported = base;
        if ((flags & kKeyExchange) && enc.size() == 16) {
            const Bytes e = rc4(base.data(), 16, enc.data(), 16);
            std::copy(e.begin(), e.end(), exported.begin());
        }
        // The MIC over all three messages, when the blob says one's there (MsvAvFlags bit 2).
        bool has_mic = false;
        for (size_t at = 44; at + 4 <= nt.size();) {   // (16 proof + 28 fixed, then AV pairs)
            const uint16_t id = get16(&nt[at]), l = get16(&nt[at + 2]);
            if (id == kAvEol || at + 4 + l > nt.size()) break;
            if (id == kAvFlags && l == 4) has_mic = get32(&nt[at + 4]) & 2;
            at += 4 + l;
        }
        if (has_mic) {
            if (a.size() < 88) return false;
            Bytes zeroed = a;
            std::fill(zeroed.begin() + 72, zeroed.begin() + 88, 0);
            Bytes all = negotiate_msg_;
            all.insert(all.end(), challenge_msg_.begin(), challenge_msg_.end());
            all.insert(all.end(), zeroed.begin(), zeroed.end());
            const Key mic = hmacMd5(exported.data(), 16, all);
            if (CRYPTO_memcmp(mic.data(), &a[72], 16) != 0) return false;
        }
        return true;
    }

    // ── TREE_CONNECT ─────────────────────────────────────────────────────────────────────────────

    static constexpr uint32_t kPipeTree = 0xFFFF;
    static constexpr uint32_t kFileClosed = 0xC0000128;

    Out treeConnect(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 8) return fail(0xC000000D);
        const uint16_t at = get16(r + 4), len = get16(r + 6);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        const std::string path = utf8(&m[at], len);
        const std::string name = path.substr(path.rfind('\\') + 1);
        Out o;
        const bool ipc = ::strcasecmp(name.c_str(), "IPC$") == 0;
        size_t which = 0;
        while (!ipc && which < shares_.size() && ::strcasecmp(name.c_str(), shares_[which].name.c_str()) != 0) ++which;
        if (!ipc && which == shares_.size()) return fail(kStatusBadShare);
        if (!ipc && !mayOpen(shares_[which])) return fail(kStatusAccessDenied);   // (a folder for some people only, or not for guests)
        share_ = ipc ? nullptr : &shares_[which];
        o.tree = ipc ? kPipeTree : static_cast<uint32_t>(which + 1);
        put16(o.body, 16);
        o.body.push_back(ipc ? kSharePipe : kShareDisk);
        o.body.push_back(0);
        put32(o.body, 0x30);   // (no offline caching)
        put32(o.body, 0);
        put32(o.body, ipc || !share_->writable ? 0x001200A9 : 0x001F01FF);
        return o;
    }

    // ── files ────────────────────────────────────────────────────────────────────────────────────

    struct Entry { std::string name; struct stat st{}; };
    struct Open {
        int fd = -1;
        std::string path;           // inside the share, "/" between, "" its top
        bool dir = false, pipe = false, remove = false, can_write = false;
        uint32_t tree = 0;
        std::vector<Entry> list;
        size_t pos = 0;
        bool listed = false;
        Bytes pipe_out;
    };

    Open* find(const uint8_t* id) {
        uint64_t v = wire::get64(id + 8);
        if (v == ~0ull && current_related_) v = last_file_.volatile_;
        const auto it = opens_.find(v);
        return it == opens_.end() || it->second.tree != tree_ ? nullptr : &it->second;
    }

    static uint64_t filetime(const timespec& t) {
        return static_cast<uint64_t>(t.tv_sec) * 10000000ull + static_cast<uint64_t>(t.tv_nsec) / 100 + 116444736000000000ull;
    }
    static uint64_t now() { timespec t{}; ::clock_gettime(CLOCK_REALTIME, &t); return filetime(t); }
    static uint32_t attributes(const struct stat& st, const std::string& name) {
        uint32_t a = S_ISDIR(st.st_mode) ? kAttrDirectory : 0x20;   // (archive, as Windows' own files are)
        if (!name.empty() && name[0] == '.' && name != "." && name != "..") a |= kAttrHidden;
        return a;
    }
    static void times(Bytes& b, const struct stat& st) {
        wire::put64(b, filetime(st.st_birthtim.tv_sec > 0 ? st.st_birthtim : st.st_mtim));
        wire::put64(b, filetime(st.st_atim));
        wire::put64(b, filetime(st.st_mtim));
        wire::put64(b, filetime(st.st_ctim));
    }
    static uint64_t allocated(const struct stat& st) { return S_ISDIR(st.st_mode) ? 0 : static_cast<uint64_t>(st.st_blocks) * 512; }
    static uint64_t size(const struct stat& st) { return S_ISDIR(st.st_mode) ? 0 : static_cast<uint64_t>(st.st_size); }

    static uint32_t statusOf(int e) {
        switch (e) {
        case ENOENT: return kStatusNotFound;
        case ENOTDIR: return kStatusPathNotFound;
        case EEXIST: return kStatusCollision;
        case EACCES: case EPERM: case EROFS: return kStatusAccessDenied;
        case ENOSPC: case EDQUOT: return kStatusDiskFull;
        case EISDIR: return kStatusIsDirectory;
        case ENOTEMPTY: return kStatusNotEmpty;
        case ENAMETOOLONG: case EINVAL: case EILSEQ: return kStatusInvalidName;
        case ENOTCAPABLE: case ELOOP: return kStatusAccessDenied;   // (a path that would leave the folder)
        default: return 0xC0000001;   // unsuccessful
        }
    }

    // A client's name for a file → ours: "\" to "/", none of "." or ".." or ':' (streams), nothing
    // empty between.
    static bool cleanPath(const std::string& in, std::string& out) {
        out.clear();
        std::string part;
        const auto flush = [&]() {
            if (part.empty()) return true;
            if (part == "." || part == ".." || part.find(':') != std::string::npos || part.find('\0') != std::string::npos) return false;
            part = nameFromWire(part);
            if (part == "." || part == "..") return false;
            if (!out.empty()) out += '/';
            out += part;
            part.clear();
            return true;
        };
        for (char c : in) {
            if (c == '\\' || c == '/') { if (!flush()) return false; }
            else part += c;
        }
        return flush() && out.size() < 4096;
    }

    // The folder a path is in, opened beneath the share, and its last part.
    int parentOf(const std::string& path, std::string& base) {
        const size_t cut = path.rfind('/');
        base = cut == std::string::npos ? path : path.substr(cut + 1);
        const std::string dir = cut == std::string::npos ? "." : path.substr(0, cut);
        return ::openat(share_->dir, dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_RESOLVE_BENEATH);
    }

    // A path as its names are written here. To Windows "report.docx" and "Report.docx" are one
    // name, here two: a part that isn't there is looked for whatever the case (the exact one goes
    // before). What's nowhere stays as it was asked for.
    std::string asHere(const std::string& path) {
        std::string out;
        for (size_t from = 0; from < path.size();) {
            const size_t end = std::min(path.find('/', from), path.size());
            std::string part = path.substr(from, end - from);
            const std::string folder = out;
            if (!out.empty()) out += '/';
            struct stat st{};
            if (::fstatat(share_->dir, (out + part).c_str(), &st, AT_RESOLVE_BENEATH | AT_SYMLINK_NOFOLLOW) != 0) {
                const int fd = ::openat(share_->dir, folder.empty() ? "." : folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_RESOLVE_BENEATH);
                DIR* dir = fd >= 0 ? ::fdopendir(fd) : nullptr;
                if (!dir) { if (fd >= 0) ::close(fd); return out + path.substr(from); }
                const std::string want = shared::lowerCase(wireName(part));    // (written with the stand-ins themselves, too)
                bool found = false;
                while (const dirent* e = ::readdir(dir)) {      // (small letters are as long as capitals)
                    const std::string seen = wireName(e->d_name);
                    if (seen.size() != want.size() || shared::lowerCase(seen) != want) continue;
                    if (!found || part > e->d_name) part = e->d_name;       // (of several, always the same one)
                    found = true;
                }
                ::closedir(dir);
                if (!found) return out + path.substr(from);
            }
            out += part;
            from = end + 1;
        }
        return out;
    }

    Out create(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 56) return fail(0xC000000D);
        const uint32_t access = get32(r + 24), disposition = get32(r + 36), options = get32(r + 40);
        const uint16_t at = get16(r + 44), len = get16(r + 46);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        std::string path;
        if (!cleanPath(utf8(&m[at], len), path)) return fail(kStatusInvalidName);
        const bool wants_write = access & (kWriteData | kAppend | kWriteAttributes | kDelete | kGenericWrite | 0x10000000 /* generic all */ | 0x40 /* delete child */ | 0x10 /* write EA */);
        const bool maximum = access & 0x02000000;
        const bool deleting = (options & 0x1000) != 0;   // FILE_DELETE_ON_CLOSE
        const bool creates = disposition != kOpen && disposition != kOverwrite;
        if (!share_->writable && (wants_write || deleting || (creates && disposition != kOpenIf) || disposition == kOverwrite || disposition == kOverwriteIf || disposition == kSupersede))
            return fail(kStatusAccessDenied);
        if (path.empty() && (deleting || (access & kDelete))) return fail(kStatusAccessDenied);   // (never the share itself)
        const bool can_write = share_->writable && (wants_write || maximum);
        struct stat st{};
        bool exists = path.empty() || ::fstatat(share_->dir, path.c_str(), &st, AT_RESOLVE_BENEATH | AT_SYMLINK_NOFOLLOW) == 0;
        if (!exists && errno == ENOENT) {
            path = asHere(path);
            exists = ::fstatat(share_->dir, path.c_str(), &st, AT_RESOLVE_BENEATH | AT_SYMLINK_NOFOLLOW) == 0;
        }
        if (!exists && errno != ENOENT) return fail(statusOf(errno));
        if (path.empty() && ::fstat(share_->dir, &st) != 0) return fail(statusOf(errno));
        if (exists && S_ISLNK(st.st_mode)) {   // (a link: followed only if it stays inside)
            if (::fstatat(share_->dir, path.c_str(), &st, AT_RESOLVE_BENEATH) != 0) return fail(statusOf(errno == ENOENT ? ENOENT : EACCES));
        }
        uint32_t action = 1;   // opened
        if (exists && disposition == kCreateNew) return fail(kStatusCollision);
        if (!exists && (disposition == kOpen || disposition == kOverwrite)) {
            // (Its folder not there is another word.)
            std::string b;
            const int p = parentOf(path, b);
            if (p < 0) return fail(kStatusPathNotFound);
            ::close(p);
            return fail(kStatusNotFound);
        }
        const bool want_dir = options & kDirectoryFile, want_file = options & kNonDirectoryFile;
        int fd = -1;
        if (!exists) {
            std::string base;
            const int p = parentOf(path, base);
            if (p < 0) return fail(errno == ENOENT ? kStatusPathNotFound : statusOf(errno));
            if (want_dir) {
                if (::mkdirat(p, base.c_str(), 0755) != 0) { const int e = errno; ::close(p); return fail(statusOf(e)); }
                fd = ::openat(p, base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            } else {
                fd = ::openat(p, base.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
            }
            const int e = errno;
            ::close(p);
            if (fd < 0) return fail(statusOf(e));
            action = 2;   // created
        } else {
            const bool is_dir = S_ISDIR(st.st_mode);
            if (want_dir && !is_dir) return fail(kStatusNotDirectory);
            if (want_file && is_dir) return fail(kStatusIsDirectory);
            int flags = O_CLOEXEC | O_RESOLVE_BENEATH;
            if (is_dir) flags |= O_RDONLY | O_DIRECTORY;
            else flags |= can_write ? O_RDWR : O_RDONLY;
            if (!is_dir && (disposition == kOverwrite || disposition == kOverwriteIf || disposition == kSupersede)) { flags |= O_TRUNC; action = 3; }
            fd = ::openat(share_->dir, path.empty() ? "." : path.c_str(), flags);
            if (fd < 0 && can_write && !is_dir && (errno == EACCES || errno == EROFS) && !wants_write) {
                fd = ::openat(share_->dir, path.c_str(), (flags & ~O_RDWR) | O_RDONLY);   // (MAXIMUM_ALLOWED: what can be had)
            }
            if (fd < 0) return fail(statusOf(errno));
        }
        if (::fstat(fd, &st) != 0) { ::close(fd); return fail(statusOf(errno)); }
        const uint64_t id = ++next_open_;
        Open& o = opens_[id];
        o.tree = tree_;
        o.fd = fd;
        o.path = path;
        o.dir = S_ISDIR(st.st_mode);
        o.remove = deleting;
        o.can_write = can_write && !o.dir;
        if (deleting && o.dir && !emptyDir(fd)) { ::close(fd); opens_.erase(id); return fail(kStatusNotEmpty); }
        Out out;
        Bytes& b = out.body;
        put16(b, 89); b.push_back(0); b.push_back(0); put32(b, action);
        times(b, st);
        put64(b, allocated(st)); put64(b, size(st));
        put32(b, attributes(st, path.substr(path.rfind('/') + 1))); put32(b, 0);
        put64(b, id); put64(b, id);
        put32(b, 0); put32(b, 0);
        return out;
    }

    static bool emptyDir(int fd) {
        const int d = ::dup(fd);
        if (d < 0) return false;
        DIR* dir = ::fdopendir(d);
        if (!dir) { ::close(d); return false; }
        ::rewinddir(dir);
        bool empty = true;
        while (const dirent* e = ::readdir(dir))
            if (std::strcmp(e->d_name, ".") && std::strcmp(e->d_name, "..")) { empty = false; break; }
        ::closedir(dir);
        return empty;
    }

    Out close(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 24) return fail(0xC000000D);
        Open* o = find(r + 8);
        if (!o) return fail(kFileClosed);
        const bool post = get16(r + 2) & 1;
        struct stat st{};
        const bool was = o->fd >= 0 && ::fstat(o->fd, &st) == 0, have = post && was;
        uint32_t status = kStatusOk;
        if (o->fd >= 0) ::close(o->fd);
        if (o->remove && !o->path.empty()) {
            std::string base;
            const int p = parentOf(o->path, base);
            // (Still the one that was opened? Another may have been put in its place meanwhile.)
            struct stat there{};
            if (p >= 0 && was && ::fstatat(p, base.c_str(), &there, 0) == 0 && (there.st_ino != st.st_ino || there.st_dev != st.st_dev)) status = kStatusOk;
            else if (p < 0 || ::unlinkat(p, base.c_str(), o->dir ? AT_REMOVEDIR : 0) != 0) status = statusOf(errno);
            if (p >= 0) ::close(p);
        }
        opens_.erase(wire::get64(r + 16) == ~0ull && current_related_ ? last_file_.volatile_ : wire::get64(r + 16));
        Out out;
        out.status = status;
        Bytes& b = out.body;
        put16(b, 60); put16(b, have ? 1 : 0); put32(b, 0);
        if (have) { times(b, st); put64(b, allocated(st)); put64(b, size(st)); put32(b, attributes(st, "")); }
        else b.resize(60, 0);
        if (status != kStatusOk) b.clear();
        return out;
    }

    Out read(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 48) return fail(0xC000000D);
        const uint32_t len = get32(r + 4);
        const uint64_t off = get64(r + 8);
        Open* o = find(r + 16);
        if (!o) return fail(kFileClosed);
        if (len > kMost) return fail(0xC000000D);
        Bytes data;
        if (o->pipe) {
            if (o->pipe_out.empty()) return fail(0xC00000D9);   // pipe empty
            const size_t n = std::min<size_t>(len, o->pipe_out.size());
            data.assign(o->pipe_out.begin(), o->pipe_out.begin() + n);
            o->pipe_out.erase(o->pipe_out.begin(), o->pipe_out.begin() + n);
        } else {
            if (o->dir) return fail(0xC0000010);   // invalid device request
            data.resize(len);
            const ssize_t got = ::pread(o->fd, data.data(), len, static_cast<off_t>(off));
            if (got < 0) return fail(statusOf(errno));
            if (got == 0 && len > 0) return fail(kStatusEndOfFile);
            data.resize(static_cast<size_t>(got));
        }
        Out out;
        Bytes& b = out.body;
        put16(b, 17); b.push_back(kHeader + 16); b.push_back(0); put32(b, static_cast<uint32_t>(data.size())); put32(b, 0); put32(b, 0);
        b.insert(b.end(), data.begin(), data.end());
        return out;
    }

    Out write(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 48) return fail(0xC000000D);
        const uint16_t at = get16(r + 2);
        const uint32_t len = get32(r + 4);
        const uint64_t off = get64(r + 8);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        Open* o = find(r + 16);
        if (!o) return fail(kFileClosed);
        if (o->pipe) {
            o->pipe_out = rpcAnswer(Bytes(m.begin() + at, m.begin() + at + len));
        } else {
            if (o->dir) return fail(0xC0000010);
            if (!o->can_write) return fail(kStatusAccessDenied);
            for (uint32_t done = 0; done < len;) {
                const ssize_t w = ::pwrite(o->fd, &m[at + done], len - done, static_cast<off_t>(off + done));
                if (w < 0) return fail(statusOf(errno));
                done += static_cast<uint32_t>(w);
            }
        }
        Out out;
        put16(out.body, 17); put16(out.body, 0); put32(out.body, len); put32(out.body, 0); put16(out.body, 0); put16(out.body, 0);
        return out;
    }

    // ── QUERY_DIRECTORY (MS-FSCC 2.4: the classes clients use) ────────────────────────────────────

public:
    static bool matches(const std::string& pattern, const std::string& as_written) {
        if (pattern == "*" || pattern.empty()) return true;
        // '*' and '?' (and Windows' '<' '>' '"' as they mostly mean), case aside.
        std::string p;
        for (char c : shared::lowerCase(pattern)) p += c == '<' ? '*' : c == '>' ? '?' : c == '"' ? '.' : c;
        const std::string name = shared::lowerCase(as_written);
        size_t pi = 0, ni = 0, star = std::string::npos, back = 0;
        const auto more = [&name](size_t i) { return i < name.size() && (static_cast<unsigned char>(name[i]) & 0xC0) == 0x80; };
        while (ni < name.size()) {
            if (pi < p.size() && p[pi] == '?') { ++pi; do ++ni; while (more(ni)); }                    // (a letter, not a byte of one)
            else if (pi < p.size() && p[pi] == name[ni]) { ++pi; ++ni; }
            else if (pi < p.size() && p[pi] == '*') { star = pi++; back = ni; }
            else if (star != std::string::npos) { pi = star + 1; ni = ++back; }
            else return false;
        }
        while (pi < p.size() && p[pi] == '*') ++pi;
        return pi == p.size();
    }
private:

    Out queryDirectory(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 32) return fail(0xC000000D);
        const uint8_t klass = r[2], flags = r[3];
        const uint16_t at = get16(r + 24), len = get16(r + 26);
        const uint32_t room = std::min<uint32_t>(get32(r + 28), kMost);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        Open* o = find(r + 8);
        if (!o) return fail(kFileClosed);
        if (!o->dir) return fail(0xC000000D);
        if (klass != 1 && klass != 2 && klass != 3 && klass != 12 && klass != 0x25 && klass != 0x26) return fail(0xC0000003);
        const bool first = !o->listed || (flags & (1 | 0x10));
        if (first) {
            o->list.clear();
            o->pos = 0;
            o->listed = true;
            const std::string pattern = utf8(&m[at], len);
            const int d = ::dup(o->fd);
            DIR* dir = d >= 0 ? ::fdopendir(d) : nullptr;
            if (!dir) { if (d >= 0) ::close(d); return fail(statusOf(errno)); }
            ::rewinddir(dir);
            while (const dirent* e = ::readdir(dir)) {
                const std::string name = e->d_name;
                if (!matches(pattern, wireName(name))) continue;
                if (o->path.empty() && name == "..") continue;   // (the share's top has no parent to show)
                Entry en;
                en.name = name;
                if (::fstatat(o->fd, e->d_name, &en.st, AT_SYMLINK_NOFOLLOW) != 0) continue;
                if (S_ISLNK(en.st.st_mode) && ::fstatat(o->fd, e->d_name, &en.st, AT_RESOLVE_BENEATH) != 0) continue;   // (links out aren't shown)
                if (!S_ISDIR(en.st.st_mode) && !S_ISREG(en.st.st_mode)) continue;
                o->list.push_back(std::move(en));
                if (o->list.size() > 200000) break;
            }
            ::closedir(dir);
            std::sort(o->list.begin(), o->list.end(), [](const Entry& a, const Entry& b) {
                const bool da = a.name == "." || a.name == "..", db = b.name == "." || b.name == "..";
                if (da != db) return da;
                return a.name < b.name;
            });
            if (o->list.empty()) return fail(0xC000000F);   // no such file
        }
        if (o->pos >= o->list.size()) return fail(kStatusNoMoreFiles);
        Bytes out;
        size_t last_at = 0;
        bool any = false;
        while (o->pos < o->list.size()) {
            const Entry& e = o->list[o->pos];
            const Bytes name = utf16le(wireName(e.name));
            Bytes one;
            put32(one, 0); put32(one, 0);
            if (klass == 12) {   // FileNamesInformation
                put32(one, static_cast<uint32_t>(name.size()));
            } else {
                times(one, e.st);
                put64(one, size(e.st)); put64(one, allocated(e.st));
                put32(one, attributes(e.st, e.name));
                put32(one, static_cast<uint32_t>(name.size()));
                if (klass != 1) put32(one, 0);                                  // EaSize
                if (klass == 3 || klass == 0x25) { one.push_back(0); one.push_back(0); one.insert(one.end(), 24, 0); }   // no short name
                if (klass == 0x25) put16(one, 0);
                if (klass == 0x26) put32(one, 0);
                if (klass == 0x25 || klass == 0x26) put64(one, static_cast<uint64_t>(e.st.st_ino));
            }
            one.insert(one.end(), name.begin(), name.end());
            const size_t aligned = (out.size() + 7) & ~size_t{7};
            if (aligned + one.size() > room) break;
            if (any) { out.resize(aligned, 0); set32(out, last_at, static_cast<uint32_t>(aligned - last_at)); }
            last_at = out.size();
            out.insert(out.end(), one.begin(), one.end());
            any = true;
            ++o->pos;
            if (flags & 2) break;   // just one
        }
        if (!any) return fail(kStatusBufferOverflow == 0 ? 0 : 0xC0000023);   // buffer too small
        Out a;
        put16(a.body, 9); put16(a.body, kHeader + 8); put32(a.body, static_cast<uint32_t>(out.size()));
        a.body.insert(a.body.end(), out.begin(), out.end());
        return a;
    }

    // ── QUERY_INFO and SET_INFO ──────────────────────────────────────────────────────────────────

    Out queryInfo(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 40) return fail(0xC000000D);
        const uint8_t type = r[2], klass = r[3];
        const uint32_t room = get32(r + 4);
        Open* o = find(r + 24);
        if (!o) return fail(kFileClosed);
        Bytes b;
        bool can_cut = false;
        struct stat st{};
        if (o->pipe) { st.st_mode = S_IFREG; }
        else if (::fstat(o->fd, &st) != 0) return fail(statusOf(errno));
        const std::string base = o->path.substr(o->path.rfind('/') + 1);
        const auto basic = [&] { times(b, st); put32(b, attributes(st, base)); put32(b, 0); };
        const auto standard = [&] { put64(b, allocated(st)); put64(b, size(st)); put32(b, static_cast<uint32_t>(st.st_nlink)); b.push_back(o->remove); b.push_back(S_ISDIR(st.st_mode)); put16(b, 0); };
        if (type == kInfoFile) {
            switch (klass) {
            case 4: basic(); break;
            case 5: standard(); break;
            case 6: put64(b, static_cast<uint64_t>(st.st_ino)); break;
            case 7: put32(b, 0); break;
            case 8: put32(b, o->can_write ? 0x001F01FF : 0x001200A9); break;
            case 14: put64(b, 0); break;
            case 16: put32(b, 0); break;
            case 17: put32(b, 0); break;
            case 18: {   // FileAllInformation
                basic(); standard(); put64(b, static_cast<uint64_t>(st.st_ino)); put32(b, 0);
                put32(b, o->can_write ? 0x001F01FF : 0x001200A9); put64(b, 0); put32(b, 0); put32(b, 0);
                const Bytes n = utf16le("\\" + wirePath(o->path));
                put32(b, static_cast<uint32_t>(n.size())); b.insert(b.end(), n.begin(), n.end());
                can_cut = true;
                break;
            }
            case 22:   // FileStreamInformation: a file has its one ("::$DATA"), a folder none
                if (!S_ISDIR(st.st_mode)) {
                    const Bytes n = utf16le("::$DATA");
                    put32(b, 0); put32(b, static_cast<uint32_t>(n.size())); put64(b, size(st)); put64(b, allocated(st));
                    b.insert(b.end(), n.begin(), n.end());
                }
                can_cut = true;
                break;
            case 34: times(b, st); put64(b, allocated(st)); put64(b, size(st)); put32(b, attributes(st, base)); put32(b, 0); break;
            case 35: put32(b, attributes(st, base)); put32(b, 0); break;
            default: return fail(0xC0000003);
            }
        } else if (type == kInfoFilesystem) {
            if (o->pipe || !share_) return fail(0xC0000010);
            struct statvfs v{};
            if (::fstatvfs(o->fd >= 0 ? o->fd : share_->dir, &v) != 0) return fail(statusOf(errno));
            const uint64_t unit = v.f_frsize ? v.f_frsize : v.f_bsize;
            const uint32_t sector = 512, per = static_cast<uint32_t>(std::max<uint64_t>(1, unit / sector));
            switch (klass) {
            case 1: { const Bytes label = utf16le(share_->name); put64(b, 0); put32(b, 0x46425358); put32(b, static_cast<uint32_t>(label.size())); b.push_back(0); b.push_back(0); b.insert(b.end(), label.begin(), label.end()); can_cut = true; break; }
            case 3: put64(b, v.f_blocks * unit / (per * sector)); put64(b, v.f_bavail * unit / (per * sector)); put32(b, per); put32(b, sector); break;
            case 4: put32(b, 7); put32(b, 0); break;   // a disk
            case 5: { const Bytes fs = utf16le("NTFS"); put32(b, 0x00000007); put32(b, 255); put32(b, static_cast<uint32_t>(fs.size())); b.insert(b.end(), fs.begin(), fs.end()); can_cut = true; break; }
            case 7: put64(b, v.f_blocks * unit / (per * sector)); put64(b, v.f_bavail * unit / (per * sector)); put64(b, v.f_bfree * unit / (per * sector)); put32(b, per); put32(b, sector); break;
            case 11: for (int i = 0; i < 3; ++i) put32(b, sector); put32(b, sector); put32(b, 0); put32(b, 0); put32(b, 0); break;
            default: return fail(0xC0000003);
            }
        } else {
            return fail(0xC00000BB);   // security and quotas: not supported
        }
        Out a;
        if (b.size() > room) {
            if (!can_cut) return fail(0xC0000004);   // info length mismatch
            b.resize(room);
            a.status = kStatusBufferOverflow;
        }
        put16(a.body, 9); put16(a.body, kHeader + 8); put32(a.body, static_cast<uint32_t>(b.size()));
        a.body.insert(a.body.end(), b.begin(), b.end());
        return a;
    }

    Out setInfo(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 32) return fail(0xC000000D);
        const uint8_t type = r[2], klass = r[3];
        const uint32_t len = get32(r + 4);
        const uint16_t at = get16(r + 8);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        const uint8_t* d = &m[at];
        Open* o = find(r + 16);
        if (!o) return fail(kFileClosed);
        if (type != kInfoFile) return fail(0xC00000BB);
        if (o->pipe || !share_ || !share_->writable) return fail(kStatusAccessDenied);
        Out ok;
        put16(ok.body, 2);
        switch (klass) {
        case 4: {   // FileBasicInformation: the time written, if said
            if (len < 40) return fail(0xC0000004);
            const uint64_t w = get64(d + 16);
            if (w && w != ~0ull && w > 116444736000000000ull && !o->dir) {
                const uint64_t t = w - 116444736000000000ull;
                const timespec ts[2] = {{0, UTIME_OMIT}, {static_cast<time_t>(t / 10000000), static_cast<long>((t % 10000000) * 100)}};
                (void)::futimens(o->fd, ts);
            }
            return ok;
        }
        case kFileRename: {
            if (len < 20 || get32(d + 16) > len - 20) return fail(0xC000000D);
            std::string to;
            if (!cleanPath(utf8(d + 20, get32(d + 16)), to) || to.empty() || o->path.empty()) return fail(kStatusInvalidName);
            // Its folder as it's written here; a name that's there but for the case is that file's,
            // unless it's this very one ("a.txt" made "A.txt").
            const size_t cut = to.rfind('/');
            const std::string there_now = asHere(to);
            const bool itself = there_now == o->path;
            to = itself && cut != std::string::npos ? there_now.substr(0, cut + 1) + to.substr(cut + 1) : itself ? to : there_now;
            std::string from_base, to_base;
            const int pf = parentOf(o->path, from_base);
            const int pt = parentOf(to, to_base);
            int e = 0;
            struct stat there{};
            if (pf < 0 || pt < 0) e = errno ? errno : ENOENT;
            else if (!d[0] && !itself && ::fstatat(pt, to_base.c_str(), &there, AT_SYMLINK_NOFOLLOW) == 0) e = EEXIST;
            else if (::renameat(pf, from_base.c_str(), pt, to_base.c_str()) != 0) e = errno;
            if (pf >= 0) ::close(pf);
            if (pt >= 0) ::close(pt);
            if (e) return fail(e == ENOENT ? kStatusPathNotFound : statusOf(e));
            o->path = to;
            return ok;
        }
        case kFileDisposition:
            if (len < 1) return fail(0xC0000004);
            if (o->path.empty()) return fail(kStatusAccessDenied);
            if (d[0] && o->dir && !emptyDir(o->fd)) return fail(kStatusNotEmpty);
            o->remove = d[0] != 0;
            return ok;
        case kFileEndOfFile:
            if (len < 8) return fail(0xC0000004);
            if (o->dir || !o->can_write) return fail(kStatusAccessDenied);
            if (::ftruncate(o->fd, static_cast<off_t>(get64(d))) != 0) return fail(statusOf(errno));
            return ok;
        case 19: case 14: case 16: return ok;   // allocation, position, mode: nothing to do
        default: return fail(0xC0000003);
        }
    }

    // ── IOCTL: the share list (srvsvc on IPC$), and 3.0's check of NEGOTIATE ─────────────────────

    Out openPipe(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 56) return fail(0xC000000D);
        const uint16_t at = get16(r + 44), len = get16(r + 46);
        if (at > m.size() || len > m.size() - at) return fail(0xC000000D);
        if (::strcasecmp(utf8(&m[at], len).c_str(), "srvsvc") != 0) return fail(kStatusNotFound);
        const uint64_t id = ++next_open_;
        opens_[id].pipe = true;
        opens_[id].tree = tree_;
        Out o;
        Bytes& b = o.body;
        put16(b, 89); b.push_back(0); b.push_back(0); put32(b, 1);
        b.resize(56, 0);
        put32(b, 0x80); put32(b, 0);
        put64(b, id); put64(b, id); put32(b, 0); put32(b, 0);
        return o;
    }

    Out ioctl(const Bytes& m) {
        using namespace wire;
        const uint8_t* r = m.data() + kHeader;
        if (m.size() < kHeader + 56) return fail(0xC000000D);
        const uint32_t code = get32(r + 4), in_at = get32(r + 24), in_len = get32(r + 28);
        if (in_at > m.size() || in_len > m.size() - in_at) return fail(0xC000000D);
        const Bytes input(m.begin() + in_at, m.begin() + in_at + in_len);
        Bytes output;
        if (code == kPipeTransceive) {
            Open* o = find(r + 8);
            if (!o || !o->pipe) return fail(kFileClosed);
            output = rpcAnswer(input);
            if (output.empty()) return fail(0xC000000D);
        } else if (code == 0x00140204) {   // FSCTL_VALIDATE_NEGOTIATE_INFO (2.2.31.4)
            if (input.size() < 24) return fail(0xC000000D);
            const uint16_t count = get16(&input[22]);
            if (get32(&input[0]) != client_caps_ || std::memcmp(&input[4], client_guid_.data(), 16) != 0 ||
                get16(&input[20]) != client_mode_ || input.size() < 24u + 2 * count) return fail(kStatusAccessDenied);
            std::vector<uint16_t> said;
            for (uint16_t i = 0; i < count; ++i) said.push_back(get16(&input[24 + 2 * i]));
            if (said != client_dialects_) return fail(kStatusAccessDenied);
            uint32_t caps = kCapLargeMtu;
            if ((dialect_ == k300 || dialect_ == k302) && cipher_) caps |= kCapEncryption;
            put32(output, caps);
            output.insert(output.end(), guid_.begin(), guid_.end());
            put16(output, guest_allowed_ ? kSigningEnabled : kSigningEnabled | kSigningRequired);
            put16(output, dialect_);
        } else if (code == 0x00060194 || code == 0x000601B0) {
            return fail(0xC0000225);   // DFS referrals: not found (no DFS here)
        } else {
            return fail(0xC00000BB);
        }
        Out a;
        Bytes& b = a.body;
        put16(b, 49); put16(b, 0); put32(b, code); b.insert(b.end(), r + 8, r + 24);
        put32(b, 0); put32(b, 0); put32(b, kHeader + 48); put32(b, static_cast<uint32_t>(output.size())); put32(b, 0); put32(b, 0);
        b.insert(b.end(), output.begin(), output.end());
        return a;
    }

    // One DCE/RPC PDU in, its answer out: bind to srvsvc, and NetShareEnumAll at level 1.
    Bytes rpcAnswer(const Bytes& p) {
        using namespace wire;
        using namespace rpc;
        if (p.size() < 16 || p[0] != 5 || get16(&p[8]) > p.size()) return {};
        const uint32_t call = get32(&p[12]);
        Bytes out;
        if (p[2] == kBind) {
            if (p.size() < 28) return {};
            const uint8_t contexts = p[24];
            head(out, kBindAck, call);
            put16(out, kMaxFrag); put16(out, kMaxFrag); put32(out, 0x53f0);
            const char port[] = "\\PIPE\\srvsvc";
            put16(out, sizeof(port));
            out.insert(out.end(), port, port + sizeof(port));
            while (out.size() % 4) out.push_back(0);
            out.push_back(contexts); out.push_back(0); put16(out, 0);
            size_t at = 28;
            for (uint8_t i = 0; i < contexts; ++i) {
                if (at + 24 > p.size()) return {};
                const uint8_t transfers = p[at + 2];
                const bool srvsvc = std::memcmp(&p[at + 4], kSrvsvc, 16) == 0;
                bool ndr = false;
                for (uint8_t t = 0; t < transfers && at + 24 + 20 * t + 20 <= p.size(); ++t) ndr |= std::memcmp(&p[at + 24 + 20 * t], kNdr, 16) == 0;
                if (srvsvc && ndr) { put16(out, 0); put16(out, 0); out.insert(out.end(), kNdr, kNdr + 16); put32(out, 2); }
                else { put16(out, 2); put16(out, 2); out.insert(out.end(), 20, 0); }   // provider rejection
                at += 24 + 20 * transfers;
            }
            finish(out);
            return out;
        }
        if (p[2] == kRequest && p.size() >= 24) {
            const uint16_t opnum = get16(&p[22]);
            if (opnum != 15) {
                head(out, kFault, call);
                put32(out, 32); put16(out, 0); out.push_back(0); out.push_back(0);
                put32(out, 0x1C010002);   // nca_s_op_rng_error
                put32(out, 0);
                finish(out);
                return out;
            }
            Bytes stub;
            std::vector<std::pair<std::string, uint32_t>> shares;
            for (const ShareSpec& sh : shares_)
                if (mayOpen(sh)) shares.emplace_back(sh.name, 0);   // (and only those this person may open)
            shares.emplace_back("IPC$", 0x80000003);
            put32(stub, 1); put32(stub, 1); put32(stub, 0x20000);
            put32(stub, static_cast<uint32_t>(shares.size())); put32(stub, 0x20004);
            put32(stub, static_cast<uint32_t>(shares.size()));
            uint32_t ref = 0x20008;
            for (const auto& s : shares) { put32(stub, ref++); put32(stub, s.second); put32(stub, ref++); }
            for (const auto& s : shares) {
                Bytes t; string(t, s.first, 0); stub.insert(stub.end(), t.begin() + 4, t.end());
                Bytes c; string(c, "", 0); stub.insert(stub.end(), c.begin() + 4, c.end());
            }
            put32(stub, static_cast<uint32_t>(shares.size()));
            put32(stub, 0); put32(stub, 0);
            head(out, kResponse, call);
            put32(out, static_cast<uint32_t>(stub.size())); put16(out, 0); out.push_back(0); out.push_back(0);
            out.insert(out.end(), stub.begin(), stub.end());
            finish(out);
            return out;
        }
        return {};
    }

    // ── the socket ───────────────────────────────────────────────────────────────────────────────

    // Time limits, so that idle connections can't fill the listener's places: signing in done
    // within 30 s of connecting; after it, 15 minutes with nothing asked; and a message, once
    // begun, whole within 60 s.
    std::chrono::seconds sign_in_time_{30}, idle_time_{15 * 60}, message_time_{60};
    bool receive(Bytes& out) {
        using clock = std::chrono::steady_clock;
        uint8_t h[4];
        const auto first = signed_in_ ? clock::now() + idle_time_ : began_ + sign_in_time_;
        if (!readAll(h, 1, first)) return false;
        const auto whole = signed_in_ ? clock::now() + message_time_ : std::min(clock::now() + message_time_, began_ + sign_in_time_);
        if (!readAll(h + 1, 3, whole)) return false;
        const auto len = frameLength(h);
        if (!len || *len < 4 || *len > kMost + 4096) return false;
        out.resize(*len);
        return readAll(out.data(), out.size(), whole);
    }
    bool readAll(uint8_t* p, size_t n, std::chrono::steady_clock::time_point until) {
        for (size_t done = 0; done < n;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
            if (left <= 0) return false;
            pollfd w{fd_, POLLIN, 0};
            const int ready = ::poll(&w, 1, static_cast<int>(std::min<long long>(left, 60000)));
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) return false;
            if (ready == 0) continue;   // (the time left is looked at again)
            const ssize_t got = ::read(fd_, p + done, n - done);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            done += static_cast<size_t>(got);
        }
        return true;
    }
    bool sendAll(const Bytes& b) {
        for (size_t done = 0; done < b.size();) {
            const ssize_t n = ::send(fd_, b.data() + done, b.size() - done, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
    }

    static constexpr uint32_t kMost = 1024 * 1024 * 4;

    int fd_;
    std::vector<ShareSpec> shares_;
    const ShareSpec* share_ = nullptr;   // the one this request's tree is
    uint32_t tree_ = 0;
    static constexpr size_t kMostShares = 64;
    std::vector<Account> accounts_;
    std::string name_;
    std::array<uint8_t, 16> guid_{}, client_guid_{};
    uint32_t client_caps_ = 0;
    uint16_t client_mode_ = 0, dialect_ = 0;
    std::vector<uint16_t> client_dialects_;
    Cipher cipher_ = kNoCipher;
    Signing signing_ = kAesCmac;
    Preauth pre_;
    SessionKeys keys_{};
    bool negotiated_ = false, challenged_ = false, signed_in_ = false, seal_ = false;
    bool guest_allowed_ = false, guest_ = false;   // guests let in; this session is one
    [[nodiscard]] bool mayOpen(const ShareSpec& sh) const { return guest_ ? sh.opensForGuest() : sh.opens(user_); }
    std::string user_, checked_user_;   // who signed in (as their account has it); whose proof was checked
    // Wrong passwords on this connection: each waits longer, and the third ends it.
    static constexpr int kMostWrong = 3;
    int wrong_ = 0;
    bool give_up_ = false;
    std::chrono::steady_clock::time_point began_ = std::chrono::steady_clock::now();
    Out wrongPassword() {
        challenged_ = false;
        std::this_thread::sleep_for(std::chrono::seconds(1 << std::min(wrong_, 2)));   // (1 s, 2 s, then 4)
        if (++wrong_ >= kMostWrong) give_up_ = true;
        return fail(kStatusLogonFailure);
    }
    uint64_t session_ = 0;
    std::array<uint8_t, 8> challenge_{};
    Bytes negotiate_msg_, challenge_msg_, mechs_;
    std::map<uint64_t, Open> opens_;
    uint64_t next_open_ = 0;
    bool current_related_ = false;
    FileId last_file_{};
};

}  // namespace fbx::xserver::smb
