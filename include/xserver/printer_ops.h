#pragma once
// What printer.add takes: a queue's name, the printer's address, what to show and where it
// stands, a line each. The root daemon adds them to the printers file, one line, the four
// fields apart by tabs (none of them can hold one); only a printer by IPP at an IPv4 address,
// never a file, a program or a name. Everyone reads that file; only root writes it.
// Pure logic.

#include <algorithm>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <vector>

namespace fbx::xserver::printerops {

struct Add { std::string name, uri, shown, place; };

inline bool queueName(std::string_view s) noexcept {
    const auto alnum = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    if (s.empty() || s.size() > 60 || !alnum(s.front())) return false;
    for (const char c : s) if (!alnum(c) && c != '-' && c != '_') return false;
    return true;
}

inline constexpr const char* kPrintersFile = "/usr/local/etc/freebsdx/printers";
inline constexpr size_t      kMostPrinters = 64;

// ipp://a.b.c.d:port/path or ipps://…, the path of letters, digits, "/", "-", "_" and ".".
// `here`: this computer's own addresses too (127.x), for the tests' made-up printers.
inline bool printerUri(std::string_view s, bool here = false) {
    if (s.starts_with("ipps://")) s.remove_prefix(7);
    else if (s.starts_with("ipp://")) s.remove_prefix(6);
    else return false;
    const size_t colon = s.find(':'), slash = s.find('/');
    if (colon == s.npos || slash == s.npos || colon > 15 || slash < colon + 2 || slash > colon + 6) return false;
    in_addr a{};
    if (::inet_pton(AF_INET, std::string(s.substr(0, colon)).c_str(), &a) != 1) return false;
    const uint32_t ip = ntohl(a.s_addr);
    if (ip >> 24 == 0 || (ip >> 24 == 127 && !here) || ip >> 28 >= 14) return false;   // this computer, or no single one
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

// The printers file: a line each, what's wrong in it left out (and a name twice: the first).
inline std::vector<Add> readList(std::string_view text, bool here = false) {
    std::vector<Add> out;
    while (!text.empty() && out.size() < kMostPrinters) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == text.npos ? text.size() : nl + 1);
        Add a;
        std::string* const to[] = {&a.name, &a.uri, &a.shown, &a.place};
        bool whole = true;
        for (size_t i = 0; i < 4; ++i) {
            const size_t tab = line.find('\t');
            if ((tab == line.npos) != (i == 3)) { whole = false; break; }
            to[i]->assign(line.substr(0, tab));
            if (i < 3) line.remove_prefix(tab + 1);
        }
        if (!whole || !queueName(a.name) || !printerUri(a.uri, here) || !words(a.shown) || !words(a.place)) continue;
        if (std::any_of(out.begin(), out.end(), [&](const Add& b) { return b.name == a.name; })) continue;
        out.push_back(std::move(a));
    }
    return out;
}

// What's wrong at a printer, from its printer-state-reasons (RFC 8011): the one that matters most
// of those it gives, as shared::PrinterProblem. A "-report" is news, not a problem; of the
// "-warning"s only low ink counts (an empty tray with others full is a warning too). One we don't
// know is a problem only if it says it's an error.
inline uint32_t problemOf(const std::vector<std::string>& reasons) {
    enum : uint32_t { None, NoPaper, Jam, Open, LowInk, NoInk, Away, Attention };
    static constexpr uint32_t kRank[] = {0, 5, 7, 6, 1, 4, 2, 3};     // (by the number above: higher matters more)
    uint32_t worst = None;
    for (std::string_view r : reasons) {
        bool warning = false, error = false;
        if (r.ends_with("-report")) continue;
        if (r.ends_with("-warning")) { warning = true; r.remove_suffix(8); }
        else if (r.ends_with("-error")) { error = true; r.remove_suffix(6); }
        uint32_t p = None;
        if (r == "toner-low" || r == "marker-supply-low" || r == "developer-low" || r == "marker-waste-almost-full") p = LowInk;
        else if (warning) continue;
        else if (r == "media-empty" || r == "media-needed") p = NoPaper;
        else if (r == "media-jam") p = Jam;
        else if (r == "door-open" || r == "cover-open" || r == "interlock-open") p = Open;
        else if (r == "toner-empty" || r == "marker-supply-empty" || r == "developer-empty" || r == "marker-waste-full") p = NoInk;
        else if (r == "offline" || r == "shutdown") p = Away;
        else if (error) p = Attention;                  // (one we don't know, said to be an error)
        if (kRank[p] > kRank[worst]) worst = p;
    }
    return worst;
}

inline std::string listLine(const Add& a) { return a.name + "\t" + a.uri + "\t" + a.shown + "\t" + a.place + "\n"; }

}  // namespace fbx::xserver::printerops
