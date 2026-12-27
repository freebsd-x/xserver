#include "xserver/nearby.h"

#include "xserver/mdns_parse.h"
#include "xserver/share_names.h"
#include "xserver/unique_fd.h"
#include "xserver/ws_discovery.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace fbx::xserver::nearby {

namespace {

using Clock = std::chrono::steady_clock;
constexpr const char* kService = "_smb._tcp.local";
constexpr size_t kMostAsked = 32;                                // computers asked for their name at once

struct Link { in_addr_t address = 0, mask = 0; };                // (as on the wire)

// The networks this computer is on. Not a tunnel's: nobody's nearby there.
std::vector<Link> links() {
    std::vector<Link> out;
    ifaddrs* all = nullptr;
    if (::getifaddrs(&all) != 0) return out;
    for (const ifaddrs* i = all; i && out.size() < 8; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST) || (i->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) continue;
        const Link l{reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr, reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr};
        if (l.mask != INADDR_NONE && l.mask != 0) out.push_back(l);
    }
    ::freeifaddrs(all);
    return out;
}
bool isOn(const std::vector<Link>& links, in_addr_t a) {
    return std::any_of(links.begin(), links.end(), [a](const Link& l) { return a != l.address && (a & l.mask) == (l.address & l.mask); });
}
std::string textOf(in_addr a) {
    char s[INET_ADDRSTRLEN];
    return ::inet_ntop(AF_INET, &a, s, sizeof(s)) ? s : "";
}
sockaddr_in to(in_addr_t a, int port) {
    sockaddr_in s{};
    s.sin_len = sizeof(s);
    s.sin_family = AF_INET;
    s.sin_port = htons(static_cast<uint16_t>(port));
    s.sin_addr.s_addr = a;
    return s;
}
std::string random() {
    uint8_t b[16];
    ::arc4random_buf(b, sizeof(b));
    return wsd::uuid(b);
}

void add(std::vector<Found>& all, Found f) {
    if (all.size() >= kMost || f.address.empty()) return;
    if (!nameOfHere(f.computer)) f.computer = f.address;
    f.shown = cleaned(f.shown);
    if (f.shown.empty()) f.shown = f.computer;
    if (std::none_of(all.begin(), all.end(), [&](const Found& o) { return o.address == f.address; })) all.push_back(std::move(f));
}

// A Windows computer being asked for its name.
struct Ask {
    UniqueFd fd;
    std::string address, out, in;
    Clock::time_point until;
    size_t sent = 0;
};

// It went on as far as it can now. True: that's all, and `name` is what it said, or "".
bool goOn(Ask& a, std::string& name) {
    while (a.sent < a.out.size()) {
        const ssize_t n = ::send(a.fd.get(), a.out.data() + a.sent, a.out.size() - a.sent, MSG_NOSIGNAL);
        if (n < 0) return errno != EAGAIN && errno != ENOTCONN && errno != EINTR;
        a.sent += static_cast<size_t>(n);
    }
    while (true) {
        char b[4096];
        const ssize_t n = ::recv(a.fd.get(), b, sizeof(b), 0);
        if (n < 0) return errno != EAGAIN && errno != EINTR;
        a.in.append(b, static_cast<size_t>(n));
        // (Not before the name has ended: what's after it has come too.)
        const std::string body = wsd::bodyOf(a.in);
        if (n == 0 || a.in.size() > wsd::kMostText || body.find("Computer>") != body.rfind("Computer>")) { name = wsd::computerName(body); return true; }
    }
}

}  // namespace

Test test() {
    Test t;
    const char* e = std::getenv("FBX_NEARBY");
    if (!e || !*e) return t;
    t.on = true;
    char wall[16] = "";
    t.none = std::sscanf(e, "%5d,%5d,%15s", &t.bonjour, &t.windows, wall) < 2;
    t.firewall = std::string_view(wall) == "firewall";
    return t;
}

std::vector<Found> look(Way way, const std::function<void(const Found&)>& each, const std::atomic<bool>* stop) {
    std::vector<Found> all;
    const Test made_up = test();
    if (made_up.none) return all;
    const bool bonjour = way == Way::Bonjour;
    const auto on = made_up.on ? std::vector<Link>{} : links();
    if (!made_up.on && on.empty()) return all;

    // From any port: the answers come straight back to it, and nothing here listens to others.
    const UniqueFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!fd.isValid()) return all;
    const unsigned char ttl = bonjour ? 255 : 1, none = 0;
    (void)::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    (void)::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &none, sizeof(none));   // (this computer isn't nearby)
    const uint16_t id = static_cast<uint16_t>(::arc4random_uniform(65535) + 1);
    std::string question;
    if (bonjour) { const auto q = mdns::buildQuery({kService}, id); question.assign(q.begin(), q.end()); }
    else question = wsd::probe(random());
    const auto ask = [&] {
        if (made_up.on) {
            const auto a = to(htonl(INADDR_LOOPBACK), bonjour ? made_up.bonjour : made_up.windows);
            (void)::sendto(fd.get(), question.data(), question.size(), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
        }
        const auto a = to(htonl(bonjour ? 0xE00000FB : 0xEFFFFFFA), bonjour ? 5353 : 3702);   // 224.0.0.251, 239.255.255.250
        for (const Link& l : on) {
            const in_addr from{l.address};
            if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_IF, &from, sizeof(from)) == 0)
                (void)::sendto(fd.get(), question.data(), question.size(), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
        }
    };

    const std::string me = random();
    std::vector<Ask> asks;
    std::vector<std::string> asked;                              // each once, though it answers twice
    const auto start = Clock::now(), again = start + std::chrono::milliseconds(500), heard = start + std::chrono::milliseconds(bonjour ? 1800 : 4500);
    bool twice = false;
    size_t told = 0;
    ask();                                                       // (twice: a packet may be lost)
    for (auto now = start; (now < heard || !asks.empty()) && !(stop && *stop); now = Clock::now()) {
        if (!twice && now >= again) { twice = true; ask(); }
        std::vector<pollfd> p;
        if (now < heard) p.push_back({fd.get(), POLLIN, 0});
        for (const Ask& a : asks) p.push_back({a.fd.get(), static_cast<short>(a.sent < a.out.size() ? POLLOUT : POLLIN), 0});
        (void)::poll(p.data(), static_cast<nfds_t>(p.size()), 100);

        for (int i = 0; now < heard && i < 200; ++i) {
            char b[9000];
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            const ssize_t n = ::recvfrom(fd.get(), b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &size);
            if (n <= 0) break;
            const in_addr_t who = from.sin_addr.s_addr;
            if (made_up.on ? who != htonl(INADDR_LOOPBACK) : !isOn(on, who)) continue;
            const std::string address = textOf(from.sin_addr);
            if (bonjour) {
                const auto* bytes = reinterpret_cast<const uint8_t*>(b);
                if (n < 12 || (bytes[0] << 8 | bytes[1]) != id) continue;
                for (const auto& s : mdns::instances(mdns::parseResponse(bytes, static_cast<size_t>(n)), {kService})) {
                    if (s.port != 0 && s.port != 445) continue;  // (elsewhere than where one's opened)
                    // (Its own address, unless it answers for another on this network.)
                    in_addr said{};
                    const bool other = !made_up.on && ::inet_pton(AF_INET, s.address.c_str(), &said) == 1 && isOn(on, said.s_addr);
                    add(all, {s.label, !s.host.empty() ? s.host : s.label + ".local", other ? s.address : address});
                }
                continue;
            }
            for (const auto& d : wsd::devices({b, static_cast<size_t>(n)})) {
                if (!d.computer || asks.size() >= kMostAsked || asked.size() >= kMost || std::find(asked.begin(), asked.end(), address) != asked.end()) continue;
                const auto place = wsd::whereToAsk(d, address);
                if (!place) continue;
                asked.push_back(address);
                Ask a{UniqueFd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)), address, wsd::askName(d, *place, address, random(), me), "", now + std::chrono::seconds(2)};
                const auto there = to(who, place->port);
                if (!a.fd.isValid() || (::connect(a.fd.get(), reinterpret_cast<const sockaddr*>(&there), sizeof(there)) != 0 && errno != EINPROGRESS)) add(all, {"", "", address});
                else asks.push_back(std::move(a));
            }
        }
        std::erase_if(asks, [&](Ask& a) {
            std::string name;
            if (!goOn(a, name) && Clock::now() < a.until) return false;
            add(all, {name, name, a.address});                   // (it didn't say: its address is something to choose too)
            return true;
        });
        for (; told < all.size(); ++told) if (each) each(all[told]);
    }
    return all;
}

std::string addressOf(const std::string& computer, const std::string& expected) {
    std::atomic<bool> there{false};
    const auto each = [&](const Found& f) { if (!expected.empty() && f.address == expected && sameName(f.computer, computer)) there = true; };
    std::vector<Found> windows, all;
    const auto one = [&](Way way, std::vector<Found>& to) { try { to = look(way, each, &there); } catch (...) {} };
    std::thread other;
    try { other = std::thread([&] { one(Way::Windows, windows); }); } catch (...) {}
    const bool both = other.joinable();
    one(Way::Bonjour, all);
    if (both) other.join();
    else if (!there) one(Way::Windows, windows);                 // (no thread to be had: one after the other)
    if (there) return expected;
    all.insert(all.end(), windows.begin(), windows.end());
    std::string at;
    for (const Found& f : all) {
        if (!sameName(f.computer, computer)) continue;
        if (!at.empty() && at != f.address) return "";
        at = f.address;
    }
    return at;
}

bool answers(const std::string& address) {
    if (test().on) return true;
    const UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    auto a = to(0, 445);
    if (!fd.isValid() || ::inet_pton(AF_INET, address.c_str(), &a.sin_addr) != 1) return false;
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) return true;
    if (errno != EINPROGRESS) return false;
    pollfd p{fd.get(), POLLOUT, 0};
    int e = 0;
    socklen_t n = sizeof(e);
    return ::poll(&p, 1, 3000) == 1 && ::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &e, &n) == 0 && e == 0;
}

bool nameOfHere(std::string_view name) {
    constexpr std::string_view kLocal = ".local";
    if (!shares::goodComputer(name)) return false;
    in_addr a{};
    if (::inet_aton(std::string(name).c_str(), &a) != 0) return false;       // (it reads "16909060" and "0x1020304" too)
    if (name.find('.') == name.npos) return true;
    return name.size() > kLocal.size() && ::strncasecmp(name.data() + name.size() - kLocal.size(), kLocal.data(), kLocal.size()) == 0;
}

std::string cleaned(std::string_view s) {
    std::string out;
    size_t letters = 0;
    for (size_t i = 0; i < s.size() && letters < 60;) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (n == 0 || i + n > s.size()) { ++i; continue; }
        uint32_t u = n == 1 ? c : c & (0x7Fu >> n);
        bool good = true;
        for (size_t k = 1; k < n; ++k) {
            const auto x = static_cast<unsigned char>(s[i + k]);
            good = good && (x & 0xC0) == 0x80;
            u = u << 6 | (x & 0x3F);
        }
        if (!good) { ++i; continue; }
        const std::string_view one = s.substr(i, n);
        i += n;
        if ((n == 3 && u < 0x800) || (n == 4 && u < 0x10000) || u > 0x10FFFF || (u >= 0xD800 && u < 0xE000)) continue;
        if (u < 0x20 || (u >= 0x7F && u < 0xA0) || u == 0xAD || u == 0x61C || u == 0x180E || (u >= 0x200B && u <= 0x200F) || (u >= 0x2028 && u <= 0x202E) ||
            (u >= 0x2060 && u <= 0x206F) || (u >= 0xE000 && u < 0xF900) || u == 0xFEFF || (u >= 0xFFF0 && u <= 0xFFFF) || u >= 0xE0000) continue;
        if (u == 0x115F || u == 0x1160 || u == 0x3164 || u == 0xFFA0) continue;                    // (Hangul's empty letters)
        const bool space = u == ' ' || u == 0xA0 || u == 0x1680 || (u >= 0x2000 && u <= 0x200A) || u == 0x202F || u == 0x205F || u == 0x3000 || u == 0x2800;
        if (space && (out.empty() || out.back() == ' ')) continue;
        if (space) out += ' ';
        else out += one;
        ++letters;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool sameName(std::string_view a, std::string_view b) {
    const auto bare = [](std::string_view s) {
        constexpr std::string_view kLocal = ".local";
        if (s.ends_with('.')) s.remove_suffix(1);
        if (s.size() > kLocal.size() && ::strncasecmp(s.data() + s.size() - kLocal.size(), kLocal.data(), kLocal.size()) == 0) s.remove_suffix(kLocal.size());
        return s;
    };
    a = bare(a);
    b = bare(b);
    return !a.empty() && a.size() == b.size() && ::strncasecmp(a.data(), b.data(), a.size()) == 0;
}

}  // namespace fbx::xserver::nearby
