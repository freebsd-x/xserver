#pragma once
// WS-Discovery (UDP 3702), the asking half: how Windows computers, and network disks that do as
// they do, are found. A question to the network, whose answers say which device is there; then
// one to that device itself, over HTTP, for its name. Pure logic: the sending is nearby.cc's.
//
// The answers come from anybody. The reader below knows elements, their local names and their
// text, and nothing else of XML: with a "<!" (a DOCTYPE, CDATA) it reads nothing at all.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::wsd {

inline constexpr size_t kMostText = 64 * 1024, kMostElements = 1000;

struct Element { std::string_view name, text; };                 // the name without its prefix; the text up to the next tag

inline std::string_view trimmed(std::string_view s) {
    constexpr std::string_view kSpace = " \t\r\n";
    const size_t a = s.find_first_not_of(kSpace);
    return a == s.npos ? std::string_view{} : s.substr(a, s.find_last_not_of(kSpace) - a + 1);
}

// Every element that's opened, in order. Empty if it's too much, or broken.
inline std::vector<Element> elements(std::string_view xml) {
    std::vector<Element> out;
    if (xml.size() > kMostText) return out;
    for (size_t at = xml.find('<'); at != xml.npos; at = xml.find('<', at)) {
        const std::string_view rest = xml.substr(at);
        if (rest.starts_with("<!--")) {
            const size_t end = rest.find("-->", 4);
            if (end == rest.npos) return {};
            at += end + 3;
            continue;
        }
        if (rest.starts_with("<!")) return {};
        if (rest.starts_with("<?") || rest.starts_with("</")) {
            const size_t end = rest.find('>');
            if (end == rest.npos) return {};
            at += end + 1;
            continue;
        }
        size_t end = 1;
        for (char in = 0; end < rest.size() && (in || rest[end] != '>'); ++end) {   // (a ">" in quotes ends nothing)
            if (in) { if (rest[end] == in) in = 0; }
            else if (rest[end] == '"' || rest[end] == '\'') in = rest[end];
        }
        if (end >= rest.size() || out.size() >= kMostElements) return {};
        std::string_view name = rest.substr(1, std::min(end, rest.find_first_of(" \t\r\n/>")) - 1);
        if (const size_t colon = name.rfind(':'); colon != name.npos) name.remove_prefix(colon + 1);
        at += end + 1;
        const size_t next = xml.find('<', at);
        out.push_back({name, trimmed(xml.substr(at, next == xml.npos ? xml.npos : next - at))});
    }
    return out;
}

// What goes from an answer into a question of ours: nothing that could mean something there.
inline bool plainAddress(std::string_view s) {
    return !s.empty() && s.size() <= 200 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ':' || c == '/' || c == '.' || c == '-' || c == '_';
    });
}

struct Device {
    std::string id;                                              // "urn:uuid:…"
    bool        computer = false;                                // not a printer or the like
    std::vector<std::string> at;                                 // where it says its name can be asked for
};

// The devices of one answer.
inline std::vector<Device> devices(std::string_view xml) {
    std::vector<Device> out;
    bool in = false;
    for (const auto& [name, text] : elements(xml)) {
        if (name == "ProbeMatch") { in = true; out.emplace_back(); if (out.size() > 16) return {}; continue; }
        if (!in) continue;
        Device& d = out.back();
        if (name == "Address" && d.id.empty()) d.id = plainAddress(text) ? std::string(text) : "";
        else if (name == "Types" || name == "XAddrs") {
            std::string_view left = text;
            while (!(left = trimmed(left)).empty()) {
                const std::string_view one = left.substr(0, left.find_first_of(" \t\r\n"));
                left.remove_prefix(one.size());
                if (name == "Types") d.computer = d.computer || one.substr(one.rfind(':') + 1) == "Computer";   // (npos + 1 is 0)
                else if (d.at.size() < 8 && plainAddress(one)) d.at.emplace_back(one);
            }
        }
    }
    std::erase_if(out, [](const Device& d) { return d.id.empty(); });
    return out;
}

struct Place { uint16_t port = 5357; std::string path; };

// Where to ask `d` for its name: at the address it answered from, whatever else it says. The
// usual place if it names none.
inline std::optional<Place> whereToAsk(const Device& d, std::string_view from) {
    for (std::string_view a : d.at) {
        if (!a.starts_with("http://")) continue;
        a.remove_prefix(7);
        const size_t slash = a.find('/');
        std::string_view host = a.substr(0, slash);
        uint32_t port = 80;
        if (const size_t colon = host.find(':'); colon != host.npos) {
            const std::string digits(host.substr(colon + 1));
            if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != digits.npos) continue;
            port = static_cast<uint32_t>(std::strtoul(digits.c_str(), nullptr, 10));
            host = host.substr(0, colon);
        }
        if (host != from || port == 0 || port > 65535) continue;
        return Place{static_cast<uint16_t>(port), slash == a.npos ? "/" : std::string(a.substr(slash))};
    }
    constexpr std::string_view kUuid = "urn:uuid:";
    if (!d.id.starts_with(kUuid)) return std::nullopt;
    return Place{5357, "/" + d.id.substr(kUuid.size()) + "/"};
}

// "NAS/Workgroup:HOME" or "PC\Domain:WORK": the first part.
inline std::string computerName(std::string_view xml) {
    for (const auto& [name, text] : elements(xml))
        if (name == "Computer" && !text.empty()) return std::string(text.substr(0, text.find_first_of("/\\")));
    return "";
}

inline std::string uuid(const uint8_t (&b)[16]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 16; ++i) {
        const uint8_t v = i == 6 ? static_cast<uint8_t>((b[i] & 0x0F) | 0x40) : i == 8 ? static_cast<uint8_t>((b[i] & 0x3F) | 0x80) : b[i];
        if (i == 4 || i == 6 || i == 8 || i == 10) s += '-';
        s += kHex[v >> 4];
        s += kHex[v & 15];
    }
    return s;
}

// The questions. `id`s are random and new each time: nothing in them says who asks.
inline std::string envelope(std::string_view action, std::string_view to, std::string_view id, std::string_view more, std::string_view body) {
    std::string s = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
                    " xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\""
                    " xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\""
                    " xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2006/02/devprof\"><soap:Header><wsa:To>";
    s.append(to).append("</wsa:To><wsa:Action>").append(action).append("</wsa:Action><wsa:MessageID>urn:uuid:").append(id).append("</wsa:MessageID>");
    s.append(more).append("</soap:Header><soap:Body>").append(body).append("</soap:Body></soap:Envelope>");
    return s;
}
inline std::string probe(std::string_view id) {
    return envelope("http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe", "urn:schemas-xmlsoap-org:ws:2005:04:discovery", id, "",
                    "<wsd:Probe><wsd:Types>wsdp:Device</wsd:Types></wsd:Probe>");
}
inline std::string askName(const Device& d, const Place& p, std::string_view from, std::string_view id, std::string_view me) {
    const std::string body = envelope("http://schemas.xmlsoap.org/ws/2004/09/transfer/Get", d.id, id,
        "<wsa:ReplyTo><wsa:Address>http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous</wsa:Address></wsa:ReplyTo>"
        "<wsa:From><wsa:Address>urn:uuid:" + std::string(me) + "</wsa:Address></wsa:From>", "");
    return "POST " + p.path + " HTTP/1.1\r\nHost: " + std::string(from) + ":" + std::to_string(p.port) +
           "\r\nContent-Type: application/soap+xml\r\nUser-Agent: WSDAPI\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

// What has come of an HTTP answer's body, however much that is yet; "" if it isn't a good one.
inline std::string bodyOf(std::string_view http) {
    const size_t head = http.find("\r\n\r\n");
    if (head == http.npos || !http.starts_with("HTTP/1.") || http.size() < 12 || http.substr(8, 4) != " 200") return "";
    std::string lower(http.substr(0, head));
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    std::string_view left = http.substr(head + 4);
    if (lower.find("\r\ntransfer-encoding: chunked") == lower.npos) return std::string(left);
    std::string out;
    while (true) {
        const size_t line = left.find("\r\n");
        if (line == left.npos || line == 0 || line > 40) return out;
        const std::string size(left.substr(0, std::min(line, left.find(';'))));
        char* end = nullptr;
        const unsigned long n = std::strtoul(size.c_str(), &end, 16);
        if (end == size.c_str() || n == 0 || n > kMostText) return out;
        left.remove_prefix(line + 2);
        out.append(left.substr(0, n));
        if (left.size() < n + 2) return out;
        left.remove_prefix(n + 2);
    }
}

}  // namespace fbx::xserver::wsd
