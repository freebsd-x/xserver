#pragma once

// Phones (MTP) and cameras (PTP) on USB: what they are, from what usbconfig says of them,
// and what they're called. (xmtp talks to them: mtp_session.h.) Pure: tested with
// made-up descriptors.
//
// Neither has a kernel driver, so the kernel's list of devices (devinfo) doesn't name
// them: one is a "ugenB.A" that no driver has. Its descriptors are only readable by root
// (xsessiond's media.grant), which hands that one device to the user if it is one of these.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::usbmedia {

enum class Kind : uint32_t { None = 0, Phone = 2, Camera = 3 };   // (StickKind's numbers)

// "1.8" → bus 1, address 8: two small decimals and nothing else.
inline bool parseAddress(std::string_view s, uint32_t& bus, uint32_t& addr) {
    const size_t dot = s.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= s.size()) return false;
    const auto num = [](std::string_view t, uint32_t& out) {
        if (t.empty() || t.size() > 3) return false;
        out = 0;
        for (char c : t) { if (c < '0' || c > '9') return false; out = out * 10 + static_cast<uint32_t>(c - '0'); }
        return true;
    };
    return num(s.substr(0, dot), bus) && num(s.substr(dot + 1), addr) && bus < 256 && addr > 0 && addr < 128;
}

namespace detail {
// The value after "<field> = 0x…" on a line, or -1.
inline long hexField(std::string_view line, std::string_view field) {
    const size_t p = line.find(field);
    if (p == std::string_view::npos) return -1;
    std::string_view rest = line.substr(p + field.size());
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    if (!rest.starts_with("= 0x") && !rest.starts_with("=0x")) return -1;
    rest.remove_prefix(rest.find('x') + 1);
    long v = 0;
    size_t n = 0;
    for (; n < rest.size() && n < 8; ++n) {
        const char c = rest[n];
        const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v * 16 + d;
    }
    return n ? v : -1;
}
// The string usbconfig shows after a string index: `iProduct = 0x0002  <Pixel 8>` → Pixel 8.
inline std::string angled(std::string_view line) {
    const size_t a = line.find('<'), b = line.rfind('>');
    if (a == std::string_view::npos || b == std::string_view::npos || b <= a + 1) return {};
    return std::string(line.substr(a + 1, b - a - 1));
}
template <typename F> void forEachLine(std::string_view s, F f) {
    while (!s.empty()) {
        const size_t end = std::min(s.find('\n'), s.size());
        f(s.substr(0, end));
        s.remove_prefix(std::min(end + 1, s.size()));
    }
}
}  // namespace detail

// From `usbconfig -d ugenB.A dump_curr_config_desc`: a phone if an interface says it speaks
// MTP (Android's is vendor-specific, or still-image), a camera if one is still-image (PTP).
inline Kind kindOf(std::string_view config_desc) {
    bool phone = false, camera = false;
    long cls = -1, sub = -1;
    detail::forEachLine(config_desc, [&](std::string_view l) {
        if (l.find("bInterfaceNumber") != std::string_view::npos) cls = sub = -1;   // a new interface
        if (const long v = detail::hexField(l, "bInterfaceClass"); v >= 0) cls = v;
        if (const long v = detail::hexField(l, "bInterfaceSubClass"); v >= 0) {
            sub = v;
            if (cls == 0x06 && sub == 0x01) camera = true;
        }
        if (l.find("iInterface") != std::string_view::npos) {
            const std::string s = detail::angled(l);
            if (s == "MTP" || s.starts_with("MTP ") || s.find("(MTP)") != std::string::npos) phone = true;
        }
    });
    return phone ? Kind::Phone : camera ? Kind::Camera : Kind::None;
}

// From `usbconfig -d ugenB.A dump_device_desc`: what the maker calls it ("Pixel 8"), its maker.
struct Names { std::string product, maker; };
inline Names namesOf(std::string_view device_desc) {
    Names n;
    detail::forEachLine(device_desc, [&](std::string_view l) {
        if (l.find("iProduct") != std::string_view::npos && n.product.empty()) n.product = detail::angled(l);
        if (l.find("iManufacturer") != std::string_view::npos && n.maker.empty()) n.maker = detail::angled(l);
    });
    for (std::string* s : {&n.product, &n.maker}) {
        if (*s == "no string" || *s == "retrieving string failed") s->clear();
        for (char& c : *s) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
        while (!s->empty() && s->back() == ' ') s->pop_back();
    }
    return n;
}

// What it's called in the shell and Files.
inline std::string nameOf(const Names& n, Kind k) {
    if (!n.product.empty()) return n.product;
    const char* what = k == Kind::Camera ? "Camera" : "Phone";
    return n.maker.empty() ? std::string(what) : n.maker + " " + (k == Kind::Camera ? "camera" : "phone");
}

// Its folder's name under /media: the name, as one safe path component. Blank: none possible.
inline std::string folderOf(std::string_view name) {
    std::string out;
    for (char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '/' || u < 0x20 || u == 0x7f) out += ' ';
        else out += c;
        if (out.size() >= 60) break;
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// A folder name media.mkdir/rmdir accept: one component, not hidden, nothing odd in it.
inline bool safeFolder(std::string_view n) {
    if (n.empty() || n.size() > 64 || n.front() == '.' || n.front() == ' ') return false;
    for (char c : n) { const unsigned char u = static_cast<unsigned char>(c); if (c == '/' || u < 0x20 || u == 0x7f) return false; }
    return true;
}

// The ugen devices no driver has (their names in /dev, "ugen1.8"), less root hubs: the
// ones that may be phones or cameras. `devinfo`: what `devinfo -v` says.
inline std::vector<std::string> unclaimed(const std::vector<std::string>& ugens, std::string_view devinfo) {
    std::vector<std::string> out;
    for (const auto& u : ugens) {
        if (!u.starts_with("ugen")) continue;
        uint32_t bus = 0, addr = 0;
        if (!parseAddress(std::string_view(u).substr(4), bus, addr) || addr == 1) continue;   // (1: the bus's root hub)
        const std::string at = "ugen=" + u;
        bool claimed = false;
        for (size_t p = devinfo.find(at); p != std::string_view::npos; p = devinfo.find(at, p + 1)) {
            const size_t end = p + at.size();
            if (end == devinfo.size() || devinfo[end] == ' ' || devinfo[end] == '\n') { claimed = true; break; }
        }
        if (!claimed) out.push_back(u.substr(4));
    }
    return out;
}

}  // namespace fbx::xserver::usbmedia
