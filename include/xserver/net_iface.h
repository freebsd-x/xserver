#pragma once
// Which network adapter the computer is online with. Any: this used to go by a list of six
// names, and a USB adapter (ue0) or a newer card (igc0, ix0, rge0) was "Not connected".

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::netiface {

struct Iface {
    std::string name;
    bool address = false;     // has an IPv4 address
    bool up = false;
    bool link = true;         // false: its cable is out, or it's on no network
    bool special = false;     // the computer's own (lo0), or a tunnel's end
};

inline bool isWifi(std::string_view name) noexcept { return name.starts_with("wlan"); }

// Made for virtual machines, jails and private networks: an address on one says nothing about being online.
inline bool isVirtual(std::string_view name) noexcept {
    static constexpr std::array<std::string_view, 10> kKinds{"tailscale", "bridge", "tap", "tun", "epair", "vnet", "vether", "vboxnet", "vm-", "wg"};
    return std::ranges::any_of(kKinds, [name](std::string_view k) { return name.starts_with(k); });
}

// The one online, Wi-Fi first, or "". Not `but`.
inline std::string online(const std::vector<Iface>& all, std::string_view but) {
    std::string wired;
    for (const Iface& i : all) {
        if (!i.address || !i.up || !i.link || i.special || i.name == but || isVirtual(i.name)) continue;
        if (isWifi(i.name)) return i.name;
        if (wired.empty()) wired = i.name;
    }
    return wired;
}

} // namespace fbx::xserver::netiface
