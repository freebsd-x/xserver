#pragma once
// The printers on this network, from what they say of themselves (mDNS / DNS-SD, with
// Bonjour Printing's keys): what to show, and where to send to. Only those that need no
// driver: they take PDF, or the pictures of AirPrint or IPP Everywhere. Pure logic.
//
// All of it is what somebody on the network says: nothing gets into an address but what can
// be in one.

#include "xserver/mdns_parse.h"
#include "xserver/nearby.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <functional>
#include <map>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <vector>

namespace fbx::xserver::printers {

inline const std::vector<std::string> kServices{"_ipps._tcp.local", "_ipp._tcp.local"};
inline constexpr size_t kMost = 50;

struct Printer {
    std::string name;                // to show: "Office Laser"
    std::string model, place;        // what it says it is and where it stands; maybe ""
    std::string host;                // "printer.local": to find it by when its address changed
    std::string address;             // IPv4
    std::string uri;                 // ipps://192.168.0.9:631/ipp/print
    std::string uuid;                // the same printer by either service; maybe ""
    bool color = false, two_sided = false;
    bool operator==(const Printer&) const = default;
};

// The path of its queue, as it can stand in an address; "" if it isn't one.
inline std::string queuePath(std::string_view rp) {
    while (rp.starts_with('/')) rp.remove_prefix(1);
    if (rp.empty() || rp.size() > 120 || rp.find("..") != rp.npos || rp.find("//") != rp.npos) return {};
    const auto fine = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.'; };
    return std::ranges::all_of(rp, fine) ? std::string(rp) : std::string{};
}

// It says it takes something every program here can make.
inline bool needsNoDriver(std::string_view pdl) {
    for (size_t at = 0; at <= pdl.size();) {
        const size_t end = std::min(pdl.find(',', at), pdl.size());
        std::string one(pdl.substr(at, end - at));
        std::erase(one, ' ');
        for (char& c : one) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (one == "application/pdf" || one == "image/urf" || one == "image/pwg-raster") return true;
        at = end + 1;
    }
    return false;
}

// What the records say of printers. `from`: the address of who sent them, for a printer
// that doesn't say its own; `near`: may an address it gives be used (one on this network)?
inline std::vector<Printer> read(const std::vector<mdns::Record>& records, const std::string& from, const std::function<bool(const std::string&)>& near = {}) {
    std::vector<Printer> out;
    for (const mdns::Instance& i : mdns::instances(records, kServices)) {
        const auto said = [&](const char* key) {
            const auto it = i.txt.find(key);
            return it == i.txt.end() ? std::string{} : it->second;
        };
        const bool secure = i.service.size() > 5 && (i.service[4] == 's' || i.service[4] == 'S');
        const std::string path = queuePath(said("rp"));
        // (Port 0: it takes no jobs this way, and only says that its name is taken.)
        if (i.port == 0 || path.empty() || !needsNoDriver(said("pdl"))) continue;
        Printer p;
        in_addr a{};
        const bool own = ::inet_pton(AF_INET, i.address.c_str(), &a) == 1 && near && near(i.address);
        p.address = own ? i.address : from;
        if (::inet_pton(AF_INET, p.address.c_str(), &a) != 1) continue;
        p.host = nearby::nameOfHere(i.host) ? i.host : std::string{};
        p.model = nearby::cleaned(said("ty"));
        p.place = nearby::cleaned(said("note"));
        p.name = nearby::cleaned(i.label);
        if (p.name.empty()) p.name = !p.model.empty() ? p.model : p.address;
        p.uuid = queuePath(said("uuid"));
        p.color = said("color") == "T" || said("color") == "t";
        p.two_sided = said("duplex") == "T" || said("duplex") == "t";
        p.uri = std::string(secure ? "ipps://" : "ipp://") + p.address + ":" + std::to_string(i.port) + "/" + path;
        out.push_back(std::move(p));
    }
    return out;
}

// `more` to those known. The same printer once: by the service that's encrypted, if it has it.
inline void add(std::vector<Printer>& all, const std::vector<Printer>& more) {
    for (const Printer& p : more) {
        const auto same = std::ranges::find_if(all, [&](const Printer& o) {
            return !p.uuid.empty() && !o.uuid.empty() ? p.uuid == o.uuid && p.address == o.address : p.name == o.name && p.address == o.address;
        });
        if (same == all.end()) { if (all.size() < kMost) all.push_back(p); }
        else if (p.uri.starts_with("ipps:") && !same->uri.starts_with("ipps:")) *same = p;
    }
}

// A name for its queue: what CUPS takes (no spaces, "/", "#", "?" or quotes), and none of `taken`.
inline std::string queueName(const Printer& p, const std::vector<std::string>& taken) {
    std::string base;
    for (const char c : p.name) {
        const bool fine = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (fine) base += c;
        else if (!base.empty() && base.back() != '_') base += '_';
    }
    while (!base.empty() && (base.back() == '_' || base.back() == '-')) base.pop_back();
    while (!base.empty() && (base.front() == '-' || base.front() == '_')) base.erase(0, 1);   // (never an option of lpadmin's)
    if (base.empty()) base = "Printer";                               // (a name all in Korean, say)
    base.resize(std::min<size_t>(base.size(), 50));                   // (printer_ops.h takes 60, its number with it)
    std::string name = base;
    for (int n = 2; std::ranges::find(taken, name) != taken.end(); ++n) name = base + "_" + std::to_string(n);
    return name;
}

// One look, of about two seconds: only when somebody asks for it. Not for the compositor's
// own thread. `each` is told of every one as it's found, or found better; the look ends early
// once `stop` says so. (Tests: FBX_NEARBY, as in nearby.h; its Bonjour port.)
std::vector<Printer> look(const std::function<void(const Printer&)>& each = {}, const std::atomic<bool>* stop = nullptr);

}  // namespace fbx::xserver::printers
