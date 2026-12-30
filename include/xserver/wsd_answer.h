#pragma once
// WS-Discovery (UDP 3702) and its metadata (HTTP, port 5357), the answering half: how Windows'
// Network list finds this computer while it shares folders. ws_discovery.h is the asking half,
// and reads what's written here (the tests check one against the other).
//
//   Hello / Bye              said unasked, when it starts and stops (multicast)
//   Probe  → ProbeMatches    "which devices are there?" (wsdp:Device, or pub:Computer)
//   Resolve → ResolveMatches "where is urn:uuid:…?"
//   Get    → GetResponse     over HTTP: what this device is, and its name "OSX/Workgroup:WORKGROUP"
//
// WS-Discovery 2005/04, WS-Addressing 2004/08, WS-Transfer 2004/09, Devices Profile 2006/02, and
// Windows' "pub" names (2005/07). Pure logic: the sockets are the announcer's.

#include "ws_discovery.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::wsd {

inline constexpr std::string_view kActionProbe = "http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe",
                                  kActionResolve = "http://schemas.xmlsoap.org/ws/2005/04/discovery/Resolve",
                                  kActionGet = "http://schemas.xmlsoap.org/ws/2004/09/transfer/Get",
                                  kToDiscovery = "urn:schemas-xmlsoap-org:ws:2005:04:discovery",
                                  kAnonymous = "http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous";

// Who this computer is, here.
struct Me {
    std::string id;          // its endpoint, without "urn:uuid:" (the same each time: Windows keeps it)
    std::string name;        // "OSX"
    std::string workgroup = "WORKGROUP";
    uint64_t instance = 1;   // when it started (seconds): AppSequence's InstanceId
    uint16_t http_port = 5357;   // where it answers Get
};

// A message asked of us: its action, its id (to relate the answer to), and what it's about.
struct Asked {
    enum class Kind { Probe, Resolve, Get } kind = Kind::Probe;
    std::string message_id;
    std::vector<std::string> types;   // a Probe's, by local name ("Device", "Computer")
    std::string address;              // a Resolve's endpoint; a Get's To
};

// Ids and addresses as they may go back into ours: nothing that could mean something in XML.
inline bool plainId(std::string_view s) {
    return !s.empty() && s.size() <= 200 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ':' || c == '-' || c == '.' || c == '/' || c == '_';
    });
}

// What a message asks (nullopt: nothing we answer, or broken). Reads with ws_discovery.h's
// reader: elements, their local names and text, no DTD.
inline std::optional<Asked> readAsked(std::string_view xml) {
    const auto els = elements(xml);
    if (els.empty()) return std::nullopt;
    Asked a;
    std::string_view action, to;
    bool in_address_of = false;   // (Resolve: wsa:EndpointReference/wsa:Address)
    for (const auto& [name, text] : els) {
        if (name == "Action" && action.empty()) action = text;
        else if (name == "MessageID" && a.message_id.empty()) { if (plainId(text)) a.message_id = std::string(text); }
        else if (name == "To" && to.empty()) to = text;
        else if (name == "Types") {
            std::string_view left = text;
            while (!(left = trimmed(left)).empty() && a.types.size() < 16) {
                const std::string_view one = left.substr(0, left.find_first_of(" \t\r\n"));
                left.remove_prefix(one.size());
                a.types.emplace_back(one.substr(one.rfind(':') + 1));   // (npos + 1 is 0)
            }
        } else if (name == "EndpointReference") in_address_of = true;
        else if (name == "Address" && in_address_of && a.address.empty()) { if (plainId(text)) a.address = std::string(text); }
    }
    if (a.message_id.empty()) return std::nullopt;
    if (action == kActionProbe) a.kind = Asked::Kind::Probe;
    else if (action == kActionResolve) a.kind = Asked::Kind::Resolve;
    else if (action == kActionGet) {
        a.kind = Asked::Kind::Get;
        if (!plainId(to)) return std::nullopt;
        a.address = std::string(to);
    } else return std::nullopt;
    return a;
}

// Whether a Probe is for something we are (no types: anything).
inline bool probeIsForUs(const Asked& a) {
    if (a.types.empty()) return true;
    for (const std::string& t : a.types)
        if (t == "Device" || t == "Computer") return true;
    return false;
}

inline std::string urn(const Me& me) { return "urn:uuid:" + me.id; }
inline std::string xaddr(const Me& me, std::string_view address) { return "http://" + std::string(address) + ":" + std::to_string(me.http_port) + "/" + me.id; }

namespace answer_detail {

// Our own text, made safe in XML (names are letters anyway; a workgroup could be anything).
inline std::string esc(std::string_view s) {
    std::string o;
    for (const char c : s) {
        if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '&') o += "&amp;";
        else if (c == '"') o += "&quot;";
        else if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

inline std::string reply(std::string_view action, std::string_view to, std::string_view id, std::string_view more, std::string_view body) {
    std::string s = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
                    " xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\""
                    " xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\""
                    " xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2006/02/devprof\""
                    " xmlns:wsx=\"http://schemas.xmlsoap.org/ws/2004/09/mex\""
                    " xmlns:pub=\"http://schemas.microsoft.com/windows/pub/2005/07\"><soap:Header><wsa:To>";
    s.append(to).append("</wsa:To><wsa:Action>").append(action).append("</wsa:Action><wsa:MessageID>urn:uuid:").append(id).append("</wsa:MessageID>");
    s.append(more).append("</soap:Header><soap:Body>").append(body).append("</soap:Body></soap:Envelope>");
    return s;
}

inline std::string sequence(const Me& me, uint64_t number) {
    return "<wsd:AppSequence InstanceId=\"" + std::to_string(me.instance) + "\" MessageNumber=\"" + std::to_string(number) + "\"/>";
}
inline std::string relates(std::string_view to) { return "<wsa:RelatesTo>" + std::string(to) + "</wsa:RelatesTo>"; }

// Who we are, where: what Hello, ProbeMatch and ResolveMatch each say.
inline std::string whoWhere(const Me& me, std::string_view address, bool with_types) {
    std::string s = "<wsa:EndpointReference><wsa:Address>" + urn(me) + "</wsa:Address></wsa:EndpointReference>";
    if (with_types) s += "<wsd:Types>wsdp:Device pub:Computer</wsd:Types>";
    s += "<wsd:XAddrs>" + xaddr(me, address) + "</wsd:XAddrs><wsd:MetadataVersion>1</wsd:MetadataVersion>";
    return s;
}

}  // namespace answer_detail

// What's said unasked (`address`: ours, on the network it's said on; `number`: one more each time).
inline std::string hello(const Me& me, std::string_view address, std::string_view id, uint64_t number) {
    using namespace answer_detail;
    return reply("http://schemas.xmlsoap.org/ws/2005/04/discovery/Hello", kToDiscovery, id, sequence(me, number),
                    "<wsd:Hello>" + whoWhere(me, address, true) + "</wsd:Hello>");
}
inline std::string bye(const Me& me, std::string_view id, uint64_t number) {
    using namespace answer_detail;
    return reply("http://schemas.xmlsoap.org/ws/2005/04/discovery/Bye", kToDiscovery, id, sequence(me, number),
                    "<wsd:Bye><wsa:EndpointReference><wsa:Address>" + urn(me) + "</wsa:Address></wsa:EndpointReference></wsd:Bye>");
}

// The answer to a Probe or a Resolve, sent back to whoever asked; "" if it isn't for us.
inline std::string answerUdp(const Me& me, const Asked& a, std::string_view address, std::string_view id, uint64_t number) {
    using namespace answer_detail;
    if (a.kind == Asked::Kind::Probe && probeIsForUs(a))
        return reply("http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatches", kAnonymous, id, relates(a.message_id) + sequence(me, number),
                        "<wsd:ProbeMatches><wsd:ProbeMatch>" + whoWhere(me, address, true) + "</wsd:ProbeMatch></wsd:ProbeMatches>");
    if (a.kind == Asked::Kind::Resolve && a.address == urn(me))
        return reply("http://schemas.xmlsoap.org/ws/2005/04/discovery/ResolveMatches", kAnonymous, id, relates(a.message_id) + sequence(me, number),
                        "<wsd:ResolveMatches><wsd:ResolveMatch>" + whoWhere(me, address, true) + "</wsd:ResolveMatch></wsd:ResolveMatches>");
    return "";
}

// The answer to a Get (over HTTP): what this device is and, the part Windows shows, its name.
inline std::string getResponse(const Me& me, const Asked& a, std::string_view id) {
    using namespace answer_detail;
    if (a.kind != Asked::Kind::Get || a.address != urn(me)) return "";
    const std::string name = esc(me.name);
    std::string body =
        "<wsx:Metadata>"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/ThisDevice\"><wsdp:ThisDevice>"
        "<wsdp:FriendlyName>" + name + "</wsdp:FriendlyName><wsdp:FirmwareVersion>1.0</wsdp:FirmwareVersion>"
        "<wsdp:SerialNumber>1</wsdp:SerialNumber></wsdp:ThisDevice></wsx:MetadataSection>"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/ThisModel\"><wsdp:ThisModel>"
        "<wsdp:Manufacturer>FreeBSD-X</wsdp:Manufacturer><wsdp:ModelName>FreeBSD-X</wsdp:ModelName></wsdp:ThisModel></wsx:MetadataSection>"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/Relationship\">"
        "<wsdp:Relationship Type=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/host\"><wsdp:Host>"
        "<wsa:EndpointReference><wsa:Address>" + urn(me) + "</wsa:Address></wsa:EndpointReference>"
        "<wsdp:Types>pub:Computer</wsdp:Types><wsdp:ServiceId>" + urn(me) + "</wsdp:ServiceId>"
        "<pub:Computer>" + name + "/Workgroup:" + esc(me.workgroup) + "</pub:Computer>"
        "</wsdp:Host></wsdp:Relationship></wsx:MetadataSection></wsx:Metadata>";
    return reply("http://schemas.xmlsoap.org/ws/2004/09/transfer/GetResponse", kAnonymous, id, relates(a.message_id), body);
}

// An HTTP request, as far as it's come: its path and body once it's all there (Content-Length,
// at most kMostText); `broken` if it never will be one we answer.
struct Request {
    bool complete = false, broken = false;
    std::string path, body;
};
inline Request readRequest(std::string_view in) {
    Request r;
    const size_t head = in.find("\r\n\r\n");
    if (head == in.npos) { r.broken = in.size() > 8192; return r; }
    if (!in.starts_with("POST ")) { r.broken = true; return r; }
    const size_t sp = in.find(' ', 5);
    if (sp == in.npos || sp > head) { r.broken = true; return r; }
    r.path = std::string(in.substr(5, sp - 5));
    std::string lower(in.substr(0, head));
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const size_t cl = lower.find("\r\ncontent-length:");
    if (cl == lower.npos || lower.find("\r\ntransfer-encoding:") != lower.npos) { r.broken = true; return r; }
    const std::string digits(trimmed(std::string_view(lower).substr(cl + 17, lower.find("\r\n", cl + 2) - cl - 17)));
    if (digits.empty() || digits.size() > 6 || digits.find_first_not_of("0123456789") != digits.npos) { r.broken = true; return r; }
    const size_t n = std::stoul(digits);
    if (n > kMostText) { r.broken = true; return r; }
    if (in.size() < head + 4 + n) return r;
    r.body = std::string(in.substr(head + 4, n));
    r.complete = true;
    return r;
}

inline std::string httpAnswer(std::string_view body) {
    if (body.empty()) return "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    return "HTTP/1.1 200 OK\r\nContent-Type: application/soap+xml\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n\r\n" + std::string(body);
}

// This computer's endpoint id, the same each time from its name (Windows keeps what it found by
// this): 16 bytes from two FNV-1a hashes of it, made a version-4-shaped uuid.
inline std::string idFor(std::string_view name) {
    uint64_t h1 = 0xcbf29ce484222325ULL, h2 = 0x84222325cbf29ce4ULL;
    for (const char c : name) {
        h1 = (h1 ^ static_cast<uint8_t>(c)) * 0x100000001b3ULL;
        h2 = (h2 ^ static_cast<uint8_t>(c ^ 0x5A)) * 0x100000001b3ULL;
    }
    uint8_t b[16];
    for (int i = 0; i < 8; ++i) { b[i] = static_cast<uint8_t>(h1 >> (8 * i)); b[8 + i] = static_cast<uint8_t>(h2 >> (8 * i)); }
    return uuid(b);
}

}  // namespace fbx::xserver::wsd
