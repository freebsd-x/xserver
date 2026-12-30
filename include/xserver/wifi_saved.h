#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Pure parser for saved Wi-Fi networks from a wpa_supplicant.conf body. Reads
// the `network={ … }` blocks into a neutral list; dependency-free + testable.
namespace fbx::xserver::wifi {

struct SavedNet {
    std::string ssid;
    uint32_t    security = 1;      // 0=open, 1=WPA2, 2=WPA3
    uint32_t    auto_connect = 1;  // 0 when the block is disabled=1
};

// Classify from a network block's key_mgmt value.
inline uint32_t securityFromKeyMgmt(std::string_view km) noexcept {
    if (km.find("SAE") != std::string_view::npos) return 2;   // WPA3
    if (km.find("NONE") != std::string_view::npos) return 0;  // open
    if (km.find("WPA") != std::string_view::npos ||
        km.find("EAP") != std::string_view::npos) return 1;   // WPA2/enterprise
    return 1;                                                  // default assume secured
}

namespace detail {
// Value of `key=...` (or key="...") within a block; "" if absent.
inline std::string field(std::string_view block, std::string_view key) {
    size_t p = 0;
    while ((p = block.find(key, p)) != std::string_view::npos) {
        // ensure it's at a token boundary (start of line-ish / preceded by ws)
        bool boundary = (p == 0) || block[p - 1] == '\n' || block[p - 1] == ' ' ||
                        block[p - 1] == '\t';
        size_t after = p + key.size();
        if (boundary && after < block.size() && block[after] == '=') {
            size_t v = after + 1;
            if (v < block.size() && block[v] == '"') {
                size_t end = block.find('"', v + 1);
                if (end != std::string_view::npos)
                    return std::string(block.substr(v + 1, end - v - 1));
            }
            size_t end = v;
            while (end < block.size() && block[end] != '\n' && block[end] != ' ' &&
                   block[end] != '\t' && block[end] != '}')
                ++end;
            return std::string(block.substr(v, end - v));
        }
        p = after;
    }
    return "";
}
}  // namespace detail

inline std::vector<SavedNet> parseWpaSupplicant(std::string_view text) noexcept {
    std::vector<SavedNet> out;
    size_t pos = 0;
    while ((pos = text.find("network=", pos)) != std::string_view::npos) {
        size_t brace = text.find('{', pos);
        if (brace == std::string_view::npos) break;
        size_t end = text.find('}', brace);
        if (end == std::string_view::npos) break;
        std::string_view block = text.substr(brace + 1, end - brace - 1);
        pos = end + 1;

        std::string ssid = detail::field(block, "ssid");
        if (ssid.empty()) continue;   // skip blocks without an SSID
        SavedNet n;
        n.ssid = ssid;
        n.security = securityFromKeyMgmt(detail::field(block, "key_mgmt"));
        n.auto_connect = (detail::field(block, "disabled") == "1") ? 0u : 1u;
        out.push_back(std::move(n));
    }
    return out;
}

// ── wpa_supplicant's own text ────────────────────────────────────────────────

namespace detail {
inline int hexDigit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
inline std::string_view trimmed(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
}  // namespace detail

// Hex digits → the bytes ("" if it isn't hex).
inline std::string fromHex(std::string_view h) {
    std::string out;
    if (h.empty() || h.size() % 2) return out;
    for (size_t i = 0; i < h.size(); i += 2) {
        const int a = detail::hexDigit(h[i]), b = detail::hexDigit(h[i + 1]);
        if (a < 0 || b < 0) return {};
        out += static_cast<char>(a * 16 + b);
    }
    return out;
}

// wpa_supplicant prints a network's name with everything but plain ASCII escaped
// ("\xec\xa7\x91" for 집): back to the name itself.
inline std::string unescape(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) { out += s[i]; continue; }
        const char c = s[++i];
        if (c == 'n') out += '\n';
        else if (c == 'r') out += '\r';
        else if (c == 't') out += '\t';
        else if (c == 'e') out += '\033';
        else if (c == 'x' && i + 2 < s.size() && detail::hexDigit(s[i + 1]) >= 0 && detail::hexDigit(s[i + 2]) >= 0) {
            out += static_cast<char>(detail::hexDigit(s[i + 1]) * 16 + detail::hexDigit(s[i + 2]));
            i += 2;
        } else out += c;   // \\ and \"
    }
    return out;
}

// An ssid= value in the file: "name", P"escaped name" or hex.
inline std::string ssidValue(std::string_view v) {
    v = detail::trimmed(v);
    if (v.size() >= 2 && v.front() == '"') {
        const size_t end = v.rfind('"');
        return end > 0 ? std::string(v.substr(1, end - 1)) : std::string();
    }
    if (v.size() >= 3 && v.substr(0, 2) == "P\"") {
        const size_t end = v.rfind('"');
        return end > 1 ? unescape(v.substr(2, end - 2)) : std::string();
    }
    if (const size_t sp = v.find_first_of(" \t#"); sp != std::string_view::npos) v = v.substr(0, sp);
    return fromHex(v);
}

// The control socket's LIST_NETWORKS: what wpa_supplicant knows, for anyone in its
// group (the file itself is root's alone).
//   network id / ssid / bssid / flags
//   0 <tab> Home <tab> any <tab> [CURRENT]
struct KnownNet {
    std::string id;
    std::string ssid;
    bool        current  = false;
    bool        disabled = false;   // not joined on its own
    bool        refused  = false;   // tried, and let be for a while: the password is wrong, mostly
};
inline std::vector<KnownNet> parseListNetworks(std::string_view text) {
    std::vector<KnownNet> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        const std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        const size_t t1 = line.find('\t');
        if (t1 == std::string_view::npos || t1 == 0 || line.find_first_not_of("0123456789") != t1) continue;
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string_view::npos) continue;
        const size_t t3 = line.find('\t', t2 + 1);
        const std::string_view flags = t3 == std::string_view::npos ? std::string_view() : line.substr(t3 + 1);
        KnownNet n;
        n.id       = std::string(line.substr(0, t1));
        n.ssid     = unescape(line.substr(t1 + 1, t2 - t1 - 1));
        n.current  = flags.find("[CURRENT]") != std::string_view::npos;
        n.disabled = flags.find("[DISABLED]") != std::string_view::npos;
        n.refused  = flags.find("[TEMP-DISABLED]") != std::string_view::npos;
        if (!n.ssid.empty()) out.push_back(std::move(n));
    }
    return out;
}

// ── Editing the file (the root broker) ───────────────────────────────────────

enum class SavedEdit { Forget, AutoOn, AutoOff };

// `text` with every network called `ssid` removed, or set to be joined on its own
// or not. Nothing else changes: other networks, comments and settings stay byte
// for byte. Read as wpa_supplicant reads it: a block is a line "network={" up to a
// line "}"; '#' starts a comment. `found` says whether there was such a network; a
// file that ends inside a block is left alone.
inline std::string editSaved(std::string_view text, std::string_view ssid, SavedEdit edit, bool& found) {
    found = false;
    if (ssid.empty()) return std::string(text);
    std::string out;
    std::vector<std::string_view> block;   // the lines of the network being read
    bool in_block = false, match = false;
    auto isDisabled = [](std::string_view raw) { return detail::trimmed(raw).substr(0, 9) == "disabled="; };
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
        const std::string_view raw = text.substr(pos, end - pos);   // with its line end
        const std::string_view line = detail::trimmed(text.substr(pos, (nl == std::string_view::npos ? end : nl) - pos));
        pos = end;
        if (!in_block) {
            if (line != "network={") { out += raw; continue; }
            in_block = true;
            match = false;
            block.assign(1, raw);
            continue;
        }
        block.push_back(raw);
        if (line.substr(0, 5) == "ssid=" && ssidValue(line.substr(5)) == ssid) match = true;
        if (line != "}") continue;
        in_block = false;
        if (!match) { for (auto l : block) out += l; continue; }
        found = true;
        if (edit == SavedEdit::Forget) continue;
        for (size_t i = 0; i + 1 < block.size(); ++i)
            if (!isDisabled(block[i])) out += block[i];
        if (edit == SavedEdit::AutoOff) out += "\tdisabled=1\n";
        out += block.back();
    }
    if (in_block) { found = false; return std::string(text); }
    return out;
}

// `text` with the network `ssid_hex` in it, joined with `key` (64 hex digits) or open
// (""). One that is there already gets the new key and keeps its other settings,
// so one the user doesn't want joined on its own stays that way. Refused, and
// `text` left as it is:
//  - Protected: it's there with a login of another kind (WPA3, a company's), or
//    with a password while this one is open: anyone can set up an open network
//    with a known name, and the computer would go on joining it.
//  - Unreadable: the file ends inside a network.
enum class Saved { Ok, Protected, Unreadable };
inline std::string saveNetwork(std::string_view text, std::string_view ssid_hex, std::string_view key, Saved& result) {
    const std::string ssid = fromHex(ssid_hex);
    const std::string secret = key.empty() ? "\tkey_mgmt=NONE\n" : "\tpsk=" + std::string(key) + "\n";
    result = Saved::Unreadable;
    if (ssid.empty()) return std::string(text);
    std::string out;
    std::vector<std::string_view> block;
    bool in_block = false, match = false, there = false;
    auto starts = [](std::string_view line, std::string_view k) { return line.substr(0, k.size()) == k; };
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
        const std::string_view raw = text.substr(pos, end - pos);
        const std::string_view line = detail::trimmed(text.substr(pos, (nl == std::string_view::npos ? end : nl) - pos));
        pos = end;
        if (!in_block) {
            if (line != "network={") { out += raw; continue; }
            in_block = true;
            match = false;
            block.assign(1, raw);
            continue;
        }
        block.push_back(raw);
        if (starts(line, "ssid=") && ssidValue(line.substr(5)) == ssid) match = true;
        if (line != "}") continue;
        in_block = false;
        if (!match) { for (auto l : block) out += l; continue; }
        there = true;
        bool open = false, other = false;
        for (auto l : block) {
            const std::string_view s = detail::trimmed(l.substr(0, l.find('\n')));
            if (starts(s, "key_mgmt=")) {
                open  = s.find("NONE") != std::string_view::npos;
                other = other || s.find("EAP") != std::string_view::npos || s.find("SAE") != std::string_view::npos ||
                        s.find("8021X") != std::string_view::npos;
            }
            other = other || starts(s, "eap=") || starts(s, "sae_password=") || starts(s, "wep_key");
        }
        if (other || (key.empty() && !open)) { result = Saved::Protected; return std::string(text); }
        for (size_t i = 0; i + 1 < block.size(); ++i) {
            const std::string_view s = detail::trimmed(block[i]);
            if (!starts(s, "psk=") && !starts(s, "key_mgmt=")) out += block[i];
        }
        out += secret;
        out += block.back();
    }
    if (in_block) return std::string(text);
    if (!there) {
        if (!out.empty() && out.back() != '\n') out += '\n';
        out += "network={\n\tssid=" + std::string(ssid_hex) + "\n" + secret + "}\n";
    }
    result = Saved::Ok;
    return out;
}

// STATUS: is it connected, with network `id`?
inline bool joined(std::string_view status, std::string_view id) {
    bool completed = false, same = false;
    while (!status.empty()) {
        const size_t nl = status.find('\n');
        const std::string_view line = detail::trimmed(status.substr(0, nl));
        if (line == "wpa_state=COMPLETED") completed = true;
        if (line.substr(0, 3) == "id=") same = line.substr(3) == id;
        if (nl == std::string_view::npos) break;
        status.remove_prefix(nl + 1);
    }
    return completed && same;
}

}  // namespace fbx::xserver::wifi
