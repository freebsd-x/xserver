#pragma once

#include <sys/socket.h>
#include <arpa/inet.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// A WireGuard configuration as the root broker (xsessiond) accepts it. Files for
// wg-quick may carry commands it runs as root (PostUp and the like): those are refused, and
// nothing here ever goes to a shell. Every value is checked for what it must be (a key, an
// address, a number), so what is written and passed on is made of those only. Pure.
namespace fbx::xserver::vpn {

struct Cidr { std::string ip; int bits = 0; bool v6 = false; };
struct Peer {
    std::string public_key, preshared_key, endpoint;
    std::vector<Cidr> allowed;
    int keepalive = 0;
};
struct Conf {
    std::string private_key;
    std::vector<Cidr> address;
    std::vector<Cidr> dns;             // (bits unused)
    int mtu = 0, listen_port = 0;
    std::vector<Peer> peers;
};
enum class Result { Ok, HasCommands, Invalid };

// "wg0", "mullvad-se1": an interface's name, at most 15 characters.
inline bool ifaceName(std::string_view n) noexcept {
    if (n.empty() || n.size() > 15) return false;
    for (size_t i = 0; i < n.size(); ++i) {
        const char c = n[i];
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && (i == 0 || (c != '_' && c != '-'))) return false;
    }
    return !(n[0] >= '0' && n[0] <= '9');
}

namespace detail {
inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
inline std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}
inline bool number(std::string_view s, int max, int& out) {
    if (s.empty() || s.size() > 5) return false;
    out = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        out = out * 10 + (c - '0');
    }
    return out <= max;
}
// 32 bytes in base64: 43 characters and "=".
inline bool key(std::string_view s) {
    if (s.size() != 44 || s[43] != '=') return false;
    for (char c : s.substr(0, 43))
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '+' || c == '/')) return false;
    return true;
}
inline bool cidr(std::string_view s, Cidr& out) {
    const size_t slash = s.find('/');
    const std::string ip(s.substr(0, slash));
    unsigned char raw[16];
    char text[INET6_ADDRSTRLEN];
    out.v6 = ip.find(':') != std::string::npos;
    const int af = out.v6 ? AF_INET6 : AF_INET;
    if (::inet_pton(af, ip.c_str(), raw) != 1 || !::inet_ntop(af, raw, text, sizeof(text))) return false;
    out.ip = text;
    out.bits = out.v6 ? 128 : 32;
    return slash == std::string_view::npos || (number(s.substr(slash + 1), out.bits, out.bits));
}
inline bool endpoint(std::string_view s) {
    const size_t colon = s.rfind(':');
    int port = 0;
    if (colon == std::string_view::npos || !number(s.substr(colon + 1), 65535, port) || port == 0) return false;
    std::string_view host = s.substr(0, colon);
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') {
        Cidr c;
        host = host.substr(1, host.size() - 2);
        return host.find('/') == std::string_view::npos && cidr(host, c) && c.v6;
    }
    if (host.empty() || host.size() > 253 || host.front() == '-' || host.front() == '.') return false;
    for (char c : host)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-')) return false;
    return true;
}
// Each item of "a, b, c".
template <typename F> inline bool each(std::string_view list, F f) {
    while (true) {
        const size_t comma = list.find(',');
        if (!f(trim(list.substr(0, comma)))) return false;
        if (comma == std::string_view::npos) return true;
        list.remove_prefix(comma + 1);
    }
}
}  // namespace detail

inline Result parse(std::string_view text, Conf& out) {
    using namespace detail;
    out = {};
    enum { None, Interface, InPeer } section = None;
    bool commands = false, bad = text.size() > 16384, seen = false;
    size_t pos = 0;
    while (pos < text.size() && !bad) {
        const size_t nl = text.find('\n', pos);
        std::string_view line = text.substr(pos, (nl == std::string_view::npos ? text.size() : nl) - pos);
        pos = nl == std::string_view::npos ? text.size() : nl + 1;
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        const std::string low = lower(line);
        if (low == "[interface]") { bad = seen; seen = true; section = Interface; continue; }
        if (low == "[peer]") { out.peers.emplace_back(); section = InPeer; continue; }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos || section == None) { bad = true; break; }
        const std::string k = lower(trim(line.substr(0, eq)));
        const std::string_view v = trim(line.substr(eq + 1));
        if (section == Interface) {
            if (k == "preup" || k == "postup" || k == "predown" || k == "postdown") commands = true;
            else if (k == "privatekey") { bad = !key(v); out.private_key = v; }
            else if (k == "address") bad = !each(v, [&](std::string_view a) { Cidr c; const bool ok = cidr(a, c); out.address.push_back(c); return ok; });
            else if (k == "dns") {
                // (Names among them are search domains: left out.)
                (void)each(v, [&](std::string_view a) { Cidr c; if (a.find('/') == std::string_view::npos && cidr(a, c)) out.dns.push_back(c); return true; });
            }
            else if (k == "mtu") bad = !number(v, 9000, out.mtu) || (out.mtu != 0 && out.mtu < 576);
            else if (k == "listenport") bad = !number(v, 65535, out.listen_port);
            else if (k == "table") bad = lower(v) != "auto";
            else if (k != "saveconfig") bad = true;
        } else {
            Peer& p = out.peers.back();
            if (k == "publickey") { bad = !key(v); p.public_key = v; }
            else if (k == "presharedkey") { bad = !key(v); p.preshared_key = v; }
            else if (k == "endpoint") { bad = !endpoint(v); p.endpoint = v; }
            else if (k == "allowedips") bad = !v.empty() && !each(v, [&](std::string_view a) {
                Cidr c;
                if (!cidr(a, c)) return false;
                // This computer's own addresses stay its own.
                if (c.bits > 0 && (c.ip == "::1" || (!c.v6 && c.ip.rfind("127.", 0) == 0))) return false;
                p.allowed.push_back(c);
                return true;
            });
            else if (k == "persistentkeepalive") bad = lower(v) != "off" && !number(v, 65535, p.keepalive);
            else bad = true;
        }
    }
    if (commands) return Result::HasCommands;
    if (bad || out.private_key.empty() || out.address.empty() || out.peers.empty() ||
        out.address.size() > 8 || out.dns.size() > 4 || out.peers.size() > 16) return Result::Invalid;
    for (const auto& p : out.peers) if (p.public_key.empty() || p.allowed.size() > 64) return Result::Invalid;
    return Result::Ok;
}

inline std::string text(const Cidr& c) { return c.ip + "/" + std::to_string(c.bits); }

// `whole`: as kept in a file; otherwise as `wg setconf` takes it (its own settings only).
inline std::string write(const Conf& c, bool whole) {
    auto list = [](const std::vector<Cidr>& v, bool bits) {
        std::string s;
        for (const auto& x : v) s += (s.empty() ? "" : ",") + (bits ? text(x) : x.ip);
        return s;
    };
    std::string s = "[Interface]\nPrivateKey=" + c.private_key + "\n";
    if (c.listen_port) s += "ListenPort=" + std::to_string(c.listen_port) + "\n";
    if (whole) {
        s += "Address=" + list(c.address, true) + "\n";
        if (!c.dns.empty()) s += "DNS=" + list(c.dns, false) + "\n";
        if (c.mtu) s += "MTU=" + std::to_string(c.mtu) + "\n";
    }
    for (const auto& p : c.peers) {
        s += "[Peer]\nPublicKey=" + p.public_key + "\n";
        if (!p.preshared_key.empty()) s += "PresharedKey=" + p.preshared_key + "\n";
        if (!p.allowed.empty()) s += "AllowedIPs=" + list(p.allowed, true) + "\n";
        if (!p.endpoint.empty()) s += "Endpoint=" + p.endpoint + "\n";
        if (p.keepalive) s += "PersistentKeepalive=" + std::to_string(p.keepalive) + "\n";
    }
    return s;
}

// vpn.import's argument: the name on the first line, then the configuration.
inline bool parseImport(std::string_view arg, std::string& name, Conf& conf) {
    const size_t nl = arg.find('\n');
    if (nl == std::string_view::npos) return false;
    name = arg.substr(0, nl);
    return ifaceName(name) && parse(arg.substr(nl + 1), conf) == Result::Ok;
}

// A name for the interface from the file's: "My VPN (1).conf" → "MyVPN1".
inline std::string nameFrom(std::string_view file) {
    if (const size_t s = file.rfind('/'); s != std::string_view::npos) file.remove_prefix(s + 1);
    if (const size_t d = file.rfind('.'); d != std::string_view::npos) file = file.substr(0, d);
    std::string n;
    for (char c : file) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum || (!n.empty() && (c == '-' || c == '_'))) n += c;
    }
    if (!n.empty() && n[0] >= '0' && n[0] <= '9') n = "wg" + n;
    return n.substr(0, 15);
}

}  // namespace fbx::xserver::vpn
