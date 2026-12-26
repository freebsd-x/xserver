#pragma once

// The networks a scan found, as wpa_supplicant (SCAN_RESULTS) or ifconfig lists them. A
// network's name may have spaces and any letters: wpa_supplicant writes what isn't plain
// ASCII as \xec\x95\x88 (unescape, wifi_saved.h).

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "shared/protocol.h"
#include "xserver/wifi_saved.h"

namespace fbx::xserver::wifi {

namespace detail {
inline shared::WifiNetwork network(const std::string& name, std::string_view bssid, std::string_view signal, uint32_t security) {
    shared::WifiNetwork net{};
    std::memcpy(net.ssid_, name.data(), std::min(name.size(), sizeof(net.ssid_) - 1));
    std::memcpy(net.bssid_, bssid.data(), std::min(bssid.size(), sizeof(net.bssid_) - 1));
    std::from_chars(signal.data(), signal.data() + signal.size(), net.signal_strength_);
    net.is_secure_ = security ? 1 : 0;
    net.security_type_ = security;
    return net;
}
// A name of nothing, or of zeros: a hidden network's.
inline bool hidden(const std::string& name) { return name.find_first_not_of('\0') == name.npos; }
template <class F> void eachLine(std::string_view text, F&& f) {
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        f(text.substr(0, nl));
        text = nl == text.npos ? std::string_view{} : text.substr(nl + 1);
    }
}
}  // namespace detail

// "bssid / frequency / signal level / flags / ssid", then a line each with tabs between.
inline std::vector<shared::WifiNetwork> scanResults(std::string_view text) {
    std::vector<shared::WifiNetwork> out;
    detail::eachLine(text, [&](std::string_view line) {
        std::string_view part[4];
        for (auto& p : part) {
            const size_t tab = line.find('\t');
            if (tab == line.npos) return;                       // the heading, or cut short
            p = line.substr(0, tab);
            line.remove_prefix(tab + 1);
        }
        const std::string name = unescape(line);               // all that's left, spaces too
        if (detail::hidden(name)) return;
        const std::string_view flags = part[3];
        const auto has = [&](const char* w) { return flags.find(w) != flags.npos; };
        out.push_back(detail::network(name, part[0], part[2], has("SAE") ? 2 : has("WPA") || has("WEP") ? 1 : 0));
    });
    return out;
}

// `ifconfig wlan0 scan`: "SSID/MESH ID   BSSID   CHAN RATE   S:N   INT CAPS". The name is
// what stands before the address.
inline std::vector<shared::WifiNetwork> ifconfigScan(std::string_view text) {
    std::vector<shared::WifiNetwork> out;
    const auto address = [](std::string_view s) {
        if (s.size() < 17) return false;
        for (size_t i = 0; i < 17; ++i)
            if (i % 3 == 2 ? s[i] != ':' : !std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        return s.size() == 17 || s[17] == ' ';
    };
    detail::eachLine(text, [&](std::string_view line) {
        size_t at = line.find(' ');
        while (at != line.npos && !address(line.substr(at + 1))) at = line.find(' ', at + 1);
        if (at == line.npos) return;
        std::string name(line.substr(0, at));
        name.erase(name.find_last_not_of(' ') + 1);
        std::vector<std::string_view> rest;                     // address, channel, rate, S:N, interval, caps
        for (std::string_view left = line.substr(at + 1); !left.empty() && rest.size() < 6;) {
            const size_t from = left.find_first_not_of(' ');
            if (from == left.npos) break;
            const size_t to = std::min(left.find(' ', from), left.size());
            rest.push_back(left.substr(from, to - from));
            left.remove_prefix(to);
        }
        if (detail::hidden(name) || rest.size() < 6) return;
        out.push_back(detail::network(name, rest[0], rest[3], rest[5].find('P') != std::string_view::npos ? 1 : 0));
    });
    return out;
}

}  // namespace fbx::xserver::wifi
