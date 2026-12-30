#pragma once
// mDNS / DNS-SD (RFC 6762, RFC 6763), the answering half: this computer's shared folders
// announced as "_smb._tcp", so macOS's Finder, our Files and others list it, and its own
// name ("osx.local") found. What's asked is read, what's said is written: pure logic, the
// sockets are xannounce's.
//
// Asked for, and answered:
//   _services._dns-sd._udp.local  PTR  → _smb._tcp.local           (the types there are)
//   _smb._tcp.local               PTR  → NAME._smb._tcp.local      (+ its SRV, TXT, addresses)
//   NAME._smb._tcp.local          SRV  → HOST.local, the port      TXT: none (RFC 6763 §6.1)
//   HOST.local                    A, AAAA → this computer's addresses
// Probed before it's announced (§8.1), renamed if taken, and probed again if another claims a
// name later (§9), and the tie-break of two probing at once (§8.2). Not done: NSEC for what
// isn't there.

#include "mdns_parse.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::mdns {

inline constexpr uint16_t kTypeAny = 255, kClassIn = 1;
inline constexpr uint16_t kCacheFlush = 0x8000, kUnicastAsked = 0x8000;
inline constexpr uint32_t kHostTtl = 120, kOtherTtl = 4500, kLegacyTtl = 10;   // (§10; §6.7)

struct Question {
    std::string name;
    uint16_t type = 0;
    bool unicast = false;   // the QU bit: "answer me directly" (§5.4)
};

struct Query {
    uint16_t id = 0;
    std::vector<Question> questions;
};

// A query's questions (nullopt: a response, another opcode, or broken). Known answers are
// left unread: answering anyway is allowed (§7.1 only saves a packet).
inline std::optional<Query> parseQuery(const uint8_t* p, size_t n) {
    if (n < 12) return std::nullopt;
    const uint16_t flags = detail::u16(p + 2);
    if ((flags & 0x8000) || (flags & 0x7800)) return std::nullopt;   // a response; not a standard query
    Query q;
    q.id = detail::u16(p);
    const size_t qd = detail::u16(p + 4);
    size_t at = 12;
    for (size_t i = 0; i < qd && i < 32; ++i) {
        auto name = detail::readName(p, n, at);
        if (!name || at + 4 > n) return std::nullopt;
        Question one;
        one.name = std::move(*name);
        one.type = detail::u16(p + at);
        const uint16_t cls = detail::u16(p + at + 2);
        one.unicast = (cls & kUnicastAsked) != 0;
        at += 4;
        if ((cls & 0x7FFF) == kClassIn || (cls & 0x7FFF) == kTypeAny) q.questions.push_back(std::move(one));
    }
    return q;
}

// Who this computer is, on the network.
struct Me {
    std::string instance;                          // the label shown ("OSX")
    std::string host;                              // its host name's first label ("osx")
    uint16_t port = 445;
    std::vector<std::array<uint8_t, 4>> v4;        // its addresses, in network order
    std::vector<std::array<uint8_t, 16>> v6;
};

namespace detail {

inline bool same(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

// One record, written out (names uncompressed: the packets are small).
class Writer {
public:
    explicit Writer(uint16_t id, uint16_t flags) {
        u16(id);
        u16(flags);
        for (int i = 0; i < 4; ++i) u16(0);
    }
    void question(const Question& q) {
        name(q.name);
        u16(q.type);
        u16(static_cast<uint16_t>(kClassIn | (q.unicast ? kUnicastAsked : 0)));
        bump(4);
    }
    enum Section { kAnswer = 6, kAuthority = 8, kAdditional = 10 };
    // In the answer section (`additional`: the additional one; answers must all come first).
    void record(std::string_view owner, uint16_t type, bool unique, uint32_t ttl, const std::vector<uint8_t>& rdata, bool additional) {
        record(owner, type, unique, ttl, rdata, additional ? kAdditional : kAnswer);
    }
    // (The sections must come in their order: answers, authority, additional.)
    void record(std::string_view owner, uint16_t type, bool unique, uint32_t ttl, const std::vector<uint8_t>& rdata, Section section) {
        name(owner);
        u16(type);
        u16(static_cast<uint16_t>(kClassIn | (unique ? kCacheFlush : 0)));
        u16(static_cast<uint16_t>(ttl >> 16));
        u16(static_cast<uint16_t>(ttl & 0xFFFF));
        u16(static_cast<uint16_t>(rdata.size()));
        out_.insert(out_.end(), rdata.begin(), rdata.end());
        bump(section);
    }
    std::vector<uint8_t> take() { return std::move(out_); }

    static std::vector<uint8_t> nameBytes(std::string_view n) {
        std::vector<uint8_t> o;
        size_t at = 0;
        while (at < n.size()) {
            size_t dot = n.find('.', at);
            if (dot == std::string_view::npos) dot = n.size();
            const size_t len = std::min<size_t>(dot - at, 63);
            o.push_back(static_cast<uint8_t>(len));
            o.insert(o.end(), n.begin() + static_cast<std::ptrdiff_t>(at), n.begin() + static_cast<std::ptrdiff_t>(at + len));
            at = dot + 1;
        }
        o.push_back(0);
        return o;
    }

private:
    void u16(uint16_t v) {
        out_.push_back(static_cast<uint8_t>(v >> 8));
        out_.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void name(std::string_view n) {
        const auto b = nameBytes(n);
        out_.insert(out_.end(), b.begin(), b.end());
    }
    void bump(size_t at) {
        const uint16_t v = static_cast<uint16_t>((out_[at] << 8 | out_[at + 1]) + 1);
        out_[at] = static_cast<uint8_t>(v >> 8);
        out_[at + 1] = static_cast<uint8_t>(v & 0xFF);
    }
    std::vector<uint8_t> out_;
};

}  // namespace detail

inline constexpr std::string_view kSmb = "_smb._tcp.local", kServices = "_services._dns-sd._udp.local";

inline std::string instanceName(const Me& me) { return me.instance + "." + std::string(kSmb); }
inline std::string hostName(const Me& me) { return me.host + ".local"; }

namespace detail {

// What's said, by what of it's wanted: each record once.
struct Wanted {
    bool services = false, ptr = false, srv = false, txt = false, a = false, aaaa = false;
    [[nodiscard]] bool any() const { return services || ptr || srv || txt || a || aaaa; }
};

inline void write(Writer& w, const Me& me, const Wanted& ans, const Wanted& add, bool legacy, bool goodbye) {
    const auto ttl = [&](uint32_t t) -> uint32_t { return goodbye ? 0 : legacy ? std::min(t, kLegacyTtl) : t; };
    const bool flush = !legacy;
    const std::string inst = instanceName(me), host = hostName(me);
    // (Answers first, then the additional records: the sections are in that order.)
    for (const bool extra : {false, true}) {
        const Wanted& w2 = extra ? add : ans;
        if (w2.services) w.record(kServices, kTypePtr, false, ttl(kOtherTtl), Writer::nameBytes(kSmb), extra);
        if (w2.ptr) w.record(kSmb, kTypePtr, false, ttl(kOtherTtl), Writer::nameBytes(inst), extra);
        if (w2.srv) {
            std::vector<uint8_t> r = {0, 0, 0, 0, static_cast<uint8_t>(me.port >> 8), static_cast<uint8_t>(me.port & 0xFF)};
            const auto t = Writer::nameBytes(host);
            r.insert(r.end(), t.begin(), t.end());
            w.record(inst, kTypeSrv, flush, ttl(kHostTtl), r, extra);
        }
        if (w2.txt) w.record(inst, kTypeTxt, flush, ttl(kOtherTtl), {0}, extra);   // (one empty string: no keys)
        if (w2.a)
            for (const auto& a : me.v4) w.record(host, kTypeA, flush, ttl(kHostTtl), {a.begin(), a.end()}, extra);
        if (w2.aaaa)
            for (const auto& a : me.v6) w.record(host, kTypeAaaa, flush, ttl(kHostTtl), {a.begin(), a.end()}, extra);
    }
}

}  // namespace detail

// The answer to a query (empty: nothing in it is ours). `legacy`: it came from a port other
// than 5353, so the answer goes back to it alone, with its id and questions and short TTLs.
inline std::vector<uint8_t> answer(const Me& me, const Query& q, bool legacy) {
    using detail::same;
    detail::Wanted ans, add;
    const std::string inst = instanceName(me), host = hostName(me);
    for (const Question& one : q.questions) {
        const auto is = [&](uint16_t t) { return one.type == t || one.type == kTypeAny; };
        if (same(one.name, kServices) && is(kTypePtr)) ans.services = true;
        else if (same(one.name, kSmb) && is(kTypePtr)) ans.ptr = add.srv = add.txt = add.a = add.aaaa = true;
        else if (same(one.name, inst)) {
            if (is(kTypeSrv)) ans.srv = add.a = add.aaaa = true;
            if (is(kTypeTxt)) ans.txt = true;
        } else if (same(one.name, host)) {
            if (is(kTypeA) && !me.v4.empty()) ans.a = true;
            if (is(kTypeAaaa) && !me.v6.empty()) ans.aaaa = true;
        }
    }
    if (!ans.any()) return {};
    // (What's an answer isn't said again as an additional one.)
    add.srv = add.srv && !ans.srv;
    add.txt = add.txt && !ans.txt;
    add.a = add.a && !ans.a;
    add.aaaa = add.aaaa && !ans.aaaa;
    detail::Writer w(legacy ? q.id : 0, 0x8400);   // a response, authoritative
    if (legacy)
        for (const Question& one : q.questions) w.question(one);
    detail::write(w, me, ans, add, legacy, false);
    return w.take();
}

// What's said unasked: when it starts (twice, a second apart, §8.3), when its addresses change,
// and, with `goodbye`, as it stops (TTL 0: forget it now, §10.1).
inline std::vector<uint8_t> announcement(const Me& me, bool goodbye = false) {
    detail::Wanted all;
    all.services = all.ptr = all.srv = all.txt = true;
    all.a = !me.v4.empty();
    all.aaaa = !me.v6.empty();
    detail::Writer w(0, 0x8400);
    detail::write(w, me, all, {}, false, goodbye);
    return w.take();
}

// ── Is the name taken? (probing, RFC 6762 §8) ───────────────────────────────────────────────────
// Before anything is announced, asked three times 250 ms apart: is anyone "osx.local", or
// "OSX._smb._tcp.local"? With what we'd say of them, so another who probes at once can tell (§8.2).
inline std::vector<uint8_t> probe(const Me& me) {
    const std::string inst = instanceName(me), host = hostName(me);
    detail::Writer w(0, 0);
    w.question({host, kTypeAny, true});
    w.question({inst, kTypeAny, true});
    std::vector<uint8_t> srv = {0, 0, 0, 0, static_cast<uint8_t>(me.port >> 8), static_cast<uint8_t>(me.port & 0xFF)};
    const auto t = detail::Writer::nameBytes(host);
    srv.insert(srv.end(), t.begin(), t.end());
    w.record(inst, kTypeSrv, false, kHostTtl, srv, detail::Writer::kAuthority);
    for (const auto& a : me.v4) w.record(host, kTypeA, false, kHostTtl, {a.begin(), a.end()}, detail::Writer::kAuthority);
    for (const auto& a : me.v6) w.record(host, kTypeAaaa, false, kHostTtl, {a.begin(), a.end()}, detail::Writer::kAuthority);
    return w.take();
}

// Whether what someone said (a response's records) takes a name of ours: an address for our
// host's name that isn't ours, or our instance's name on another host or port. (What we'd say
// ourselves, come back to us, takes nothing.)
inline bool taken(const Me& me, const std::vector<Record>& said) {
    using detail::same;
    const std::string inst = instanceName(me), host = hostName(me);
    for (const Record& r : said) {
        if (r.ttl == 0) continue;   // (a goodbye: it's letting the name go)
        if (r.type == kTypeA && same(r.name, host)) {
            bool ours = false;
            for (const auto& a : me.v4)
                ours = ours || r.address == std::to_string(a[0]) + "." + std::to_string(a[1]) + "." + std::to_string(a[2]) + "." + std::to_string(a[3]);
            if (!ours) return true;
        } else if (r.type == kTypeSrv && same(r.name, inst) && (!same(r.target, host) || r.port != me.port)) {
            return true;
        }
    }
    return false;
}

// Two probing for the same name at once (§8.2): each has put what it would say in its probe's
// authority section. Its records for that name are compared with ours, class and type then the
// bytes of each, in order; the lower one waits a second and asks again (by then the other has the
// name, so it's renamed). True: we're the lower, so we wait.
struct Claim { uint16_t type = 0; std::vector<uint8_t> rdata; };

// A probe's authority records for `name` (another's, from its query).
inline std::vector<Claim> claimsIn(const uint8_t* p, size_t n, std::string_view name) {
    std::vector<Claim> out;
    if (n < 12 || (detail::u16(p + 2) & 0x8000)) return out;   // (a response isn't a probe)
    const size_t qd = detail::u16(p + 4), an = detail::u16(p + 6), ns = detail::u16(p + 8);
    size_t at = 12;
    for (size_t i = 0; i < qd; ++i) {
        if (!detail::readName(p, n, at) || at + 4 > n) return {};
        at += 4;
    }
    for (size_t i = 0; i < an + ns && i < 64; ++i) {
        const auto owner = detail::readName(p, n, at);
        if (!owner || at + 10 > n) return {};
        const uint16_t type = detail::u16(p + at), len = detail::u16(p + at + 8);
        at += 10;
        if (at + len > n) return {};
        if (i >= an && detail::same(*owner, name)) out.push_back({type, std::vector<uint8_t>(p + at, p + at + len)});
        at += len;
    }
    std::sort(out.begin(), out.end(), [](const Claim& a, const Claim& b) { return a.type != b.type ? a.type < b.type : a.rdata < b.rdata; });
    return out;
}

inline std::vector<Claim> ourClaims(const Me& me, std::string_view name) {
    const auto all = probe(me);
    return claimsIn(all.data(), all.size(), name);
}

// Whether ours lose to theirs (they're the greater: §8.2's lexicographic order; the same: none).
inline bool weLose(const std::vector<Claim>& ours, const std::vector<Claim>& theirs) {
    if (theirs.empty()) return false;
    for (size_t i = 0; i < ours.size() && i < theirs.size(); ++i) {
        if (ours[i].type != theirs[i].type) return ours[i].type < theirs[i].type;
        if (ours[i].rdata != theirs[i].rdata) return ours[i].rdata < theirs[i].rdata;
    }
    return ours.size() < theirs.size();
}

// The `n`-th name to try (from 2), when the first is taken: "osx-2.local", "OSX (2)" (§9: a
// number added, as macOS does).
inline Me renamed(Me me, const std::string& instance, const std::string& host, int n) {
    const std::string k = std::to_string(n);
    me.instance = instance.substr(0, 63 - k.size() - 3) + " (" + k + ")";
    me.host = host.substr(0, 63 - k.size() - 1) + "-" + k;
    return me;
}

// ── LLMNR (RFC 4795, UDP 5355): this computer by its bare name ────────────────────────────────────
// What Windows asks the network when "\\OSX\" is typed and no DNS server knows it: the name
// alone, no ".local" (mDNS isn't asked for those). The same message as DNS's; the answer goes to
// whoever asked, with its id and question, our addresses on their network.
inline constexpr uint32_t kLlmnrTtl = 30;   // (§2.8's default)

inline std::vector<uint8_t> llmnrAnswer(const Me& me, const std::vector<std::string>& names, const uint8_t* p, size_t n) {
    if (n < 12) return {};
    const uint16_t flags = detail::u16(p + 2);
    // A query (QR 0), standard (opcode 0), one question, nothing else in it (§2.1.1).
    if ((flags & 0x8000) || (flags & 0x7800) || detail::u16(p + 4) != 1 || detail::u16(p + 6) != 0 || detail::u16(p + 8) != 0) return {};
    size_t at = 12;
    const auto name = detail::readName(p, n, at);
    if (!name || at + 4 > n) return {};
    const uint16_t type = detail::u16(p + at), cls = detail::u16(p + at + 2);
    if (cls != kClassIn) return {};
    bool ours = false;
    for (const std::string& one : names) ours = ours || detail::same(*name, one);
    if (!ours) return {};
    detail::Writer w(detail::u16(p), 0x8000);
    w.question({*name, type, false});
    if (type == kTypeA || type == kTypeAny)
        for (const auto& a : me.v4) w.record(*name, kTypeA, false, kLlmnrTtl, {a.begin(), a.end()}, false);
    if (type == kTypeAaaa || type == kTypeAny)
        for (const auto& a : me.v6) w.record(*name, kTypeAaaa, false, kLlmnrTtl, {a.begin(), a.end()}, false);
    return w.take();   // (none of that type: an answer with none, so it's known to be us, §2.1.1)
}

// The host's first label, made fit for a name here: letters, digits and '-', lower case.
inline std::string hostLabel(std::string_view host) {
    std::string out;
    for (const char ch : host.substr(0, host.find('.'))) {
        if (out.size() == 63) break;
        const unsigned char u = static_cast<unsigned char>(ch);
        if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || ch == '-') out += ch;
        else if (u >= 'A' && u <= 'Z') out += static_cast<char>(u - 'A' + 'a');
    }
    return out.empty() ? "freebsdx" : out;
}

}  // namespace fbx::xserver::mdns
