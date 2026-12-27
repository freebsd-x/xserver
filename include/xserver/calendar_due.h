#pragma once
// A calendar reminder that has come due: found by the data helper, which has the events, and
// put in the desktop's language and shown by the server.
#include "shared/personal_data.h"
#include "xkit/translator.h"

#include <climits>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::due {

struct Due {
    uint32_t    event = 0;
    int         day = 0, ahead = 0;           // the day it's on, and how many days that is from today
    int         start = 0;                    // minutes into the day
    int         minutes = 0;                  // until it begins (less than 0: it has begun)
    bool        all_day = false;
    std::string title, place;
};

inline std::string write(const std::vector<Due>& all) {
    using std::to_string;
    std::vector<shared::personal::Fields> out;
    for (const Due& d : all)
        out.push_back({{"event", to_string(d.event)}, {"day", to_string(d.day)}, {"ahead", to_string(d.ahead)}, {"start", to_string(d.start)},
                       {"minutes", to_string(d.minutes)}, {"all_day", d.all_day ? "1" : "0"}, {"title", d.title}, {"place", d.place}});
    return shared::personal::writeRecords(out);
}

inline std::vector<Due> read(std::string_view text) {
    std::vector<Due> out;
    for (const auto& f : shared::personal::readRecords(text)) {
        Due d;
        for (const auto& [k, v] : f) {
            const auto n = [&v = v](long long lowest, long long most) { return shared::personal::intOr(v, lowest, most, 0); };
            if (k == "event") d.event = static_cast<uint32_t>(n(0, UINT32_MAX));
            else if (k == "day") d.day = static_cast<int>(n(INT_MIN, INT_MAX));
            else if (k == "ahead") d.ahead = static_cast<int>(n(INT_MIN, INT_MAX));
            else if (k == "start") d.start = static_cast<int>(n(0, 1439));
            else if (k == "minutes") d.minutes = static_cast<int>(n(INT_MIN, INT_MAX));
            else if (k == "all_day") d.all_day = v == "1";
            else if (k == "title") d.title = v;
            else if (k == "place") d.place = v;
        }
        out.push_back(std::move(d));
    }
    return out;
}

struct Notice { std::string title, message; };
// On the event loop, where the language can change.
inline Notice said(const Due& d) {
    const std::string when = d.minutes <= 0 ? xkit::tr("Now") : d.minutes == 1 ? xkit::tr("In a minute") : d.minutes < 120 ? xkit::trf("In {0} minutes", {std::to_string(d.minutes)})
                           : d.ahead == 0 ? xkit::tr("Today") : d.ahead == 1 ? xkit::tr("Tomorrow") : shared::personal::dayText(d.day);
    char clock[16] = "";
    if (!d.all_day) std::snprintf(clock, sizeof(clock), "%02d:%02d", d.start / 60, d.start % 60);
    return {when + ": " + d.title, (d.all_day ? xkit::tr("All day") : std::string(clock)) + (d.place.empty() ? "" : " · " + d.place)};
}

}  // namespace fbx::xserver::due
