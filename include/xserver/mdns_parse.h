#pragma once
// mDNS / DNS-SD (RFC 6762, RFC 6763), the asking half: a query for a service type
// (e.g. "_googlecast._tcp.local"), and what the answers say: each instance, its host,
// port, address and TXT keys. Pure logic: the sending is the caller's.
//
// A query sent from a port other than 5353 is a "legacy unicast" one (RFC 6762 §6.7):
// responders answer it straight to the port it came from. No daemon, no root.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::mdns {

inline constexpr uint16_t kTypeA = 1, kTypePtr = 12, kTypeTxt = 16, kTypeAaaa = 28, kTypeSrv = 33;

// A query for the PTR records of each name in `names` (one packet). `id`: the
// transaction id, echoed in legacy unicast replies.
inline std::vector<uint8_t> buildQuery(const std::vector<std::string>& names, uint16_t id = 0) {
    std::vector<uint8_t> out;
    const auto u16 = [&out](uint16_t v) {
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    u16(id);
    u16(0);   // flags: a standard query
    u16(static_cast<uint16_t>(names.size()));
    u16(0);
    u16(0);
    u16(0);
    for (const std::string& name : names) {
        size_t at = 0;
        while (at < name.size()) {
            size_t dot = name.find('.', at);
            if (dot == std::string::npos) dot = name.size();
            const size_t len = std::min<size_t>(dot - at, 63);
            out.push_back(static_cast<uint8_t>(len));
            out.insert(out.end(), name.begin() + static_cast<std::ptrdiff_t>(at), name.begin() + static_cast<std::ptrdiff_t>(at + len));
            at = dot + 1;
        }
        out.push_back(0);
        u16(kTypePtr);
        u16(1);   // class IN (the unicast-response bit unneeded: a legacy query gets unicast anyway)
    }
    return out;
}

struct Record {
    std::string name;
    uint16_t type = 0;
    uint32_t ttl = 0;
    // By type: PTR's target, SRV's target (with port), A's / AAAA's address (text), TXT's
    // strings.
    std::string target;
    uint16_t port = 0;
    std::string address;
    std::vector<std::string> txt;
};

namespace detail {

// A name at `at` (labels, maybe compressed: RFC 1035 §4.1.4). Moves `at` past it.
inline std::optional<std::string> readName(const uint8_t* p, size_t n, size_t& at) {
    std::string name;
    size_t pos = at;
    bool jumped = false;
    int hops = 0;
    while (true) {
        if (pos >= n) return std::nullopt;
        const uint8_t len = p[pos];
        if (len == 0) {
            if (!jumped) at = pos + 1;
            break;
        }
        if ((len & 0xC0) == 0xC0) {
            if (pos + 1 >= n || ++hops > 16) return std::nullopt;   // (a loop of pointers)
            const size_t to = static_cast<size_t>(len & 0x3F) << 8 | p[pos + 1];
            if (!jumped) at = pos + 2;
            jumped = true;
            if (to >= n) return std::nullopt;
            pos = to;
            continue;
        }
        if ((len & 0xC0) != 0 || pos + 1 + len > n) return std::nullopt;
        if (!name.empty()) name += '.';
        name.append(reinterpret_cast<const char*>(p + pos + 1), len);
        if (name.size() > 255) return std::nullopt;
        pos += 1 + len;
    }
    return name;
}

inline uint16_t u16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
inline uint32_t u32(const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3]; }

}  // namespace detail

// Every answer, authority and additional record of a response (empty: not one, or
// broken).
inline std::vector<Record> parseResponse(const uint8_t* p, size_t n) {
    std::vector<Record> out;
    if (n < 12) return out;
    const uint16_t flags = detail::u16(p + 2);
    if (!(flags & 0x8000)) return out;   // a query, not a response
    const size_t qd = detail::u16(p + 4), an = detail::u16(p + 6), ns = detail::u16(p + 8), ar = detail::u16(p + 10);
    size_t at = 12;
    for (size_t i = 0; i < qd; ++i) {
        if (!detail::readName(p, n, at) || at + 4 > n) return {};
        at += 4;
    }
    for (size_t i = 0; i < an + ns + ar && out.size() < 256; ++i) {
        Record r;
        auto name = detail::readName(p, n, at);
        if (!name || at + 10 > n) return out;
        r.name = std::move(*name);
        r.type = detail::u16(p + at);
        r.ttl = detail::u32(p + at + 4);
        const size_t len = detail::u16(p + at + 8);
        at += 10;
        if (at + len > n) return out;
        const size_t end = at + len;
        size_t q = at;
        switch (r.type) {
            case kTypePtr:
                if (auto t = detail::readName(p, n, q)) r.target = std::move(*t);
                break;
            case kTypeSrv:
                if (len >= 7) {
                    r.port = detail::u16(p + at + 4);
                    q = at + 6;
                    if (auto t = detail::readName(p, n, q)) r.target = std::move(*t);
                }
                break;
            case kTypeA:
                if (len == 4) r.address = std::to_string(p[at]) + "." + std::to_string(p[at + 1]) + "." + std::to_string(p[at + 2]) + "." + std::to_string(p[at + 3]);
                break;
            case kTypeTxt:
                while (q < end) {
                    const size_t l = p[q];
                    if (q + 1 + l > end) break;
                    if (l) r.txt.emplace_back(reinterpret_cast<const char*>(p + q + 1), l);
                    q += 1 + l;
                }
                break;
            default: break;
        }
        at = end;
        out.push_back(std::move(r));
    }
    return out;
}

// A service instance found: "Living Room TV._googlecast._tcp.local" and what's known of it.
struct Instance {
    std::string name;       // the instance's full name
    std::string service;    // the type it answered for ("_googlecast._tcp.local")
    std::string label;      // its first label ("Living Room TV")
    std::string host;
    uint16_t port = 0;
    std::string address;    // IPv4, if given
    std::map<std::string, std::string> txt;
    // What to show: a TXT friendly name (Chromecast's fn=, AirPlay's model aside), else the label.
    [[nodiscard]] std::string displayName() const {
        if (const auto it = txt.find("fn"); it != txt.end() && !it->second.empty()) return it->second;
        return label;
    }
};

// What the records (from any number of responses) say of the instances of these types.
inline std::vector<Instance> instances(const std::vector<Record>& records, const std::vector<std::string>& services) {
    const auto lower = [](std::string s) {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    };
    std::vector<Instance> out;
    for (const Record& r : records) {
        if (r.type != kTypePtr) continue;
        const std::string svc = lower(r.name);
        bool wanted = false;
        for (const std::string& s : services) wanted = wanted || lower(s) == svc;
        if (!wanted || r.target.empty()) continue;
        bool seen = false;
        for (const Instance& i : out) seen = seen || lower(i.name) == lower(r.target);
        if (seen) continue;
        Instance in;
        in.name = r.target;
        in.service = r.name;
        // (Its first label may itself hold dots, escaped "\." in text form: the label is
        // what's before the service's name.)
        in.label = r.target.size() > r.name.size() + 1 && lower(r.target).ends_with("." + svc) ? r.target.substr(0, r.target.size() - r.name.size() - 1) : r.target;
        out.push_back(std::move(in));
    }
    for (Instance& in : out) {
        const std::string key = lower(in.name);
        for (const Record& r : records) {
            if (lower(r.name) != key) continue;
            if (r.type == kTypeSrv) {
                in.host = r.target;
                in.port = r.port;
            } else if (r.type == kTypeTxt) {
                for (const std::string& kv : r.txt) {
                    const size_t eq = kv.find('=');
                    if (eq == std::string::npos) in.txt[lower(kv)] = "";
                    else in.txt[lower(kv.substr(0, eq))] = kv.substr(eq + 1);
                }
            }
        }
        if (!in.host.empty())
            for (const Record& r : records)
                if (r.type == kTypeA && lower(r.name) == lower(in.host) && !r.address.empty()) {
                    in.address = r.address;
                    break;
                }
    }
    return out;
}

}  // namespace fbx::xserver::mdns
