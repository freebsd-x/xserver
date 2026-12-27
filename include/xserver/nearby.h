#pragma once

// The computers and network disks nearby that share folders, looked for only when Files asks:
// by Bonjour (Macs, many network disks) and by WS-Discovery (Windows, and disks that do as it
// does). Nothing here is told to the network but that somebody looks; nothing is kept.
//
// What's found is what somebody on the network says. A name isn't proof of who it is.

#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::nearby {

struct Found {
    std::string shown;                                           // its name, to read
    std::string computer;                                        // and to open it by (shares::goodComputer)
    std::string address;                                         // IPv4, on this network
};
enum class Way { Bonjour, Windows };

inline constexpr size_t kMost = 100;

// One look, of about two seconds, or five for Windows (they may take four to answer). Not for
// the compositor's own thread.
std::vector<Found> look(Way way);
// Where the computer of this name is now; "" if it isn't found, or if two say they're it.
std::string addressOf(const std::string& computer);

// A name from the network, to show: no control characters, nothing hidden, turning the text
// round or drawn as a sign of the desktop's; no longer than fits. "" if nothing's left.
std::string cleaned(std::string_view name);
// The same computer? In any capitals, with ".local" or without.
bool sameName(std::string_view a, std::string_view b);

// (Tests say FBX_NEARBY=none, or "<Bonjour port>,<Windows port>[,firewall]": a made-up
// computer's, on this one. Then nothing goes to the network.)
struct Test { bool on = false, none = false, firewall = false; int bonjour = 0, windows = 0; };
Test test();

}  // namespace fbx::xserver::nearby
