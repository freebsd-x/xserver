#pragma once
// What printer.add takes: a queue's name, the printer's address, what to show and where it
// stands, a line each. The root daemon hands them to a FIXED lpadmin, each as an argument of
// its own; only a printer by IPP at an IPv4 address, never a file, a program or a name.
// Pure logic.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>

namespace fbx::xserver::printerops {

struct Add { std::string name, uri, shown, place; };

inline bool queueName(std::string_view s) noexcept {
    const auto alnum = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    if (s.empty() || s.size() > 60 || !alnum(s.front())) return false;
    for (const char c : s) if (!alnum(c) && c != '-' && c != '_') return false;
    return true;
}

// ipp://a.b.c.d:port/path or ipps://…, the path of letters, digits, "/", "-", "_" and ".".
inline bool printerUri(std::string_view s) {
    if (s.starts_with("ipps://")) s.remove_prefix(7);
    else if (s.starts_with("ipp://")) s.remove_prefix(6);
    else return false;
    const size_t colon = s.find(':'), slash = s.find('/');
    if (colon == s.npos || slash == s.npos || colon > 15 || slash < colon + 2 || slash > colon + 6) return false;
    in_addr a{};
    if (::inet_pton(AF_INET, std::string(s.substr(0, colon)).c_str(), &a) != 1) return false;
    const uint32_t ip = ntohl(a.s_addr);
    if (ip >> 24 == 0 || ip >> 24 == 127 || ip >> 28 >= 14) return false;       // this computer, or no single one
    uint32_t port = 0;
    for (const char c : s.substr(colon + 1, slash - colon - 1)) {
        if (c < '0' || c > '9') return false;
        port = port * 10 + static_cast<uint32_t>(c - '0');
    }
    if (port == 0 || port > 65535) return false;
    const std::string_view path = s.substr(slash + 1);
    if (path.empty() || path.size() > 120 || path.front() == '/' || path.find("..") != path.npos || path.find("//") != path.npos) return false;
    for (const char c : path)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '/' || c == '-' || c == '_' || c == '.')) return false;
    return true;
}

inline bool words(std::string_view s) noexcept {
    if (s.size() > 250) return false;
    for (const char c : s) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return false;
    return true;
}

inline std::string write(const Add& a) { return a.name + "\n" + a.uri + "\n" + a.shown + "\n" + a.place; }

inline std::optional<Add> read(std::string_view arg) {
    Add a;
    std::string* const to[] = {&a.name, &a.uri, &a.shown, &a.place};
    for (size_t i = 0; i < 4; ++i) {
        const size_t end = arg.find('\n');
        if ((end == arg.npos) != (i == 3)) return std::nullopt;                 // four lines, no more
        to[i]->assign(arg.substr(0, end));
        if (i < 3) arg.remove_prefix(end + 1);
    }
    if (!queueName(a.name) || !printerUri(a.uri) || !words(a.shown) || !words(a.place)) return std::nullopt;
    return a;
}

}  // namespace fbx::xserver::printerops
