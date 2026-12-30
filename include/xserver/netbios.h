#pragma once
// NetBIOS name service (RFC 1001, RFC 1002; UDP 137). The answering half: this computer by its
// Windows name ("OSX"), for Windows computers that find "\\OSX\" so (LLMNR switched off, as
// companies often do). Only name queries for our own name are answered; nothing is registered
// or defended, and nothing else of NetBIOS is done. And the asking half: another computer's
// address by its Windows name, for xsmb when "\\NAS\" is typed and DNS doesn't know it. Pure
// logic: the sockets are xannounce's and xsmb's.
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::netbios {

inline constexpr uint16_t kTypeNb = 0x0020, kClassIn = 0x0001;
inline constexpr uint8_t kWorkstation = 0x00, kFileServer = 0x20;   // the suffixes asked for
inline constexpr uint32_t kTtl = 300;

// A NetBIOS name as it travels (RFC 1001 §14.1): 15 characters, capitals, padded with spaces,
// one byte for what it names; each half-byte then a letter 'A' to 'P'. 32 letters in one label.
inline std::string encode(std::string_view name, uint8_t suffix) {
    std::array<uint8_t, 16> raw;
    raw.fill(' ');
    for (size_t i = 0; i < name.size() && i < 15; ++i) {
        const char c = name[i];
        raw[i] = static_cast<uint8_t>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    }
    raw[15] = suffix;
    std::string out;
    for (const uint8_t b : raw) {
        out += static_cast<char>('A' + (b >> 4));
        out += static_cast<char>('A' + (b & 15));
    }
    return out;
}

// What a name query asks: its id, the name (decoded, spaces taken off) and suffix.
struct Asked { uint16_t id = 0; std::string name; uint8_t suffix = 0; bool broadcast = false; };

inline std::optional<Asked> readQuery(const uint8_t* p, size_t n) {
    if (n < 12 + 34 + 4) return std::nullopt;
    const uint16_t flags = static_cast<uint16_t>(p[2] << 8 | p[3]);
    // A request (R 0), a query (opcode 0), one question, no answers.
    if ((flags & 0x8000) || (flags & 0x7800) || p[4] != 0 || p[5] != 1 || p[6] != 0 || p[7] != 0) return std::nullopt;
    if (p[12] != 32) return std::nullopt;
    Asked a;
    a.id = static_cast<uint16_t>(p[0] << 8 | p[1]);
    a.broadcast = (flags & 0x0010) != 0;
    std::array<uint8_t, 16> raw{};
    for (size_t i = 0; i < 16; ++i) {
        const uint8_t hi = p[13 + 2 * i], lo = p[14 + 2 * i];
        if (hi < 'A' || hi > 'P' || lo < 'A' || lo > 'P') return std::nullopt;
        raw[i] = static_cast<uint8_t>((hi - 'A') << 4 | (lo - 'A'));
    }
    // (A scope after it, rarely: none is ours, so a name with one isn't asked of us.)
    if (p[45] != 0) return std::nullopt;
    const uint16_t type = static_cast<uint16_t>(p[46] << 8 | p[47]), cls = static_cast<uint16_t>(p[48] << 8 | p[49]);
    if (type != kTypeNb || cls != kClassIn) return std::nullopt;
    a.suffix = raw[15];
    a.name.assign(raw.begin(), raw.begin() + 15);
    while (!a.name.empty() && a.name.back() == ' ') a.name.pop_back();
    return a;
}

// The answer to a query for our name (as a workstation or a file server), with our address on
// the asker's network; empty if it isn't ours. `name`: ours, as Windows shows it ("OSX").
inline std::vector<uint8_t> answer(std::string_view name, const std::array<uint8_t, 4>& address, const uint8_t* p, size_t n) {
    const auto a = readQuery(p, n);
    if (!a || (a->suffix != kWorkstation && a->suffix != kFileServer)) return {};
    // (Compared as they travel: in capitals, 15 at most.)
    std::string ours(name.substr(0, 15));
    for (char& c : ours) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (a->name != ours) return {};
    std::vector<uint8_t> out = {static_cast<uint8_t>(a->id >> 8), static_cast<uint8_t>(a->id & 0xFF),
                                0x85, 0x00,   // a response to a query, authoritative, recursion asked
                                0, 0, 0, 1, 0, 0, 0, 0};
    out.push_back(32);
    const std::string enc = encode(ours, a->suffix);
    out.insert(out.end(), enc.begin(), enc.end());
    out.push_back(0);
    out.insert(out.end(), {0, kTypeNb, 0, kClassIn});
    out.insert(out.end(), {static_cast<uint8_t>(kTtl >> 24), static_cast<uint8_t>(kTtl >> 16), static_cast<uint8_t>(kTtl >> 8), static_cast<uint8_t>(kTtl)});
    out.insert(out.end(), {0, 6, 0, 0});   // six bytes: a unique name of a B node, then where
    out.insert(out.end(), address.begin(), address.end());
    return out;
}

// ── Asking ─────────────────────────────────────────────────────────────────────────────────────

// A broadcast name query for `name` as a file server (what's asked to reach its shares).
inline std::vector<uint8_t> query(std::string_view name, uint16_t id) {
    std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF), 0x01, 0x10,   // recursion asked, broadcast
                              0, 1, 0, 0, 0, 0, 0, 0, 32};
    const std::string e = encode(name, kFileServer);
    q.insert(q.end(), e.begin(), e.end());
    q.insert(q.end(), {0, 0, kTypeNb, 0, kClassIn});
    return q;
}

// The first IPv4 address of a positive answer to our query `id` for `name` (nullopt: not one).
inline std::optional<std::array<uint8_t, 4>> readAnswer(const uint8_t* p, size_t n, std::string_view name, uint16_t id) {
    if (n < 12 + 34 + 10 + 6) return std::nullopt;
    const uint16_t flags = static_cast<uint16_t>(p[2] << 8 | p[3]);
    if (static_cast<uint16_t>(p[0] << 8 | p[1]) != id || !(flags & 0x8000) || (flags & 0x7800) || (flags & 0x000F)) return std::nullopt;   // (rcode 0 only)
    if (p[6] != 0 || p[7] < 1 || p[12] != 32 || p[45] != 0) return std::nullopt;
    std::string ours(name.substr(0, 15));
    for (char& c : ours) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    const std::string want = encode(ours, kFileServer), want0 = encode(ours, kWorkstation);
    const std::string got(reinterpret_cast<const char*>(p + 13), 32);
    if (got != want && got != want0) return std::nullopt;
    const uint16_t type = static_cast<uint16_t>(p[46] << 8 | p[47]), len = static_cast<uint16_t>(p[54] << 8 | p[55]);
    if (type != kTypeNb || len < 6 || 56 + static_cast<size_t>(len) > n) return std::nullopt;
    return std::array<uint8_t, 4>{p[58], p[59], p[60], p[61]};   // (the first of them: 2 flag bytes, then 4)
}

}  // namespace fbx::xserver::netbios
