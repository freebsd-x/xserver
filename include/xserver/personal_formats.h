#pragma once
// Calendar files (.ics, RFC 5545) and address cards (.vcf, versions 2.1 to 4.0).

#include "shared/personal_data.h"

#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::formats {

struct Ics {
    std::vector<shared::personal::Event> events;
    uint32_t simplified = 0;       // those with something an Event can't say
};
Ics readIcs(std::string_view text);
std::string writeIcs(const std::vector<shared::personal::Event>& events);

std::vector<shared::personal::Contact> readVcf(std::string_view text);
std::string writeVcf(const std::vector<shared::personal::Contact>& contacts);

// Seconds east of Greenwich in that zone ("Europe/Paris") when its clocks show this many
// seconds since 1970. False if the system doesn't know the zone.
bool zoneOffset(const std::string& zone, long long local, int& seconds);

}  // namespace fbx::xserver::formats
