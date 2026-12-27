#pragma once

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Pure helpers for com.freebsdx.Reminder and com.freebsdx.License.
// Dependency-free / unit-testable; no syscalls.
namespace fbx::xserver::personal {

// ── Reminders ────────────────────────────────────────────────────────────────

struct Reminder {
    uint32_t    event_id = 0;
    std::string title;
    std::time_t start = 0;
    std::time_t due = 0;
};

constexpr std::time_t kOverdueWindow  = 24 * 3600;      // keep overdue ones a day
constexpr std::time_t kUpcomingWindow = 7 * 24 * 3600;  // show a week ahead

// What the list shows at `now`: not done, due within the next week, and not
// more than a day overdue; soonest first.
inline std::vector<Reminder> selectReminders(std::vector<Reminder> all, std::time_t now,
                                             const std::set<uint32_t>& done) {
    std::vector<Reminder> out;
    for (auto& r : all)
        if (!done.count(r.event_id) && r.due <= now + kUpcomingWindow && r.due >= now - kOverdueWindow)
            out.push_back(std::move(r));
    std::stable_sort(out.begin(), out.end(),
                     [](const Reminder& a, const Reminder& b) { return a.due < b.due; });
    return out;
}

// "ev-<id>" on the wire ↔ the calendar event id.
inline std::string reminderWireId(uint32_t event_id) { return "ev-" + std::to_string(event_id); }
inline bool parseReminderWireId(std::string_view s, uint32_t& id) {
    if (s.substr(0, 3) != "ev-" || s.size() < 4 || s.size() > 13) return false;
    uint64_t v = 0;
    for (char c : s.substr(3)) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v == 0 || v > 0xffffffffu) return false;
    id = static_cast<uint32_t>(v);
    return true;
}

// Done set persisted as "1;7;42".
inline std::set<uint32_t> parseIdSet(std::string_view s) {
    std::set<uint32_t> out;
    size_t start = 0;
    while (start < s.size()) {
        size_t semi = s.find(';', start);
        if (semi == std::string_view::npos) semi = s.size();
        uint32_t id;
        if (parseReminderWireId("ev-" + std::string(s.substr(start, semi - start)), id)) out.insert(id);
        start = semi + 1;
    }
    return out;
}
inline std::string formatIdSet(const std::set<uint32_t>& ids) {
    std::string s;
    for (uint32_t id : ids) s += (s.empty() ? "" : ";") + std::to_string(id);
    return s;
}

}  // namespace fbx::xserver::personal
