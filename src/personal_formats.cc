#include "xserver/personal_formats.h"
#include "xserver/user_files.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#define LIBICONV_PLUG      // (the system's, if GNU's header is found first)
#include <iconv.h>
#include <map>
#include <optional>
#include <set>

namespace fbx::xserver::formats {

using namespace shared::personal;

namespace {

// ── What both kinds of file have in common: "NAME;PARAM=VALUE:value" lines ──

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

struct Line {
    std::string name;                                   // in capitals, without a "group." before it
    std::vector<std::pair<std::string, std::string>> params;   // names in capitals; "TEL;CELL" has {"TYPE", "CELL"}
    std::string value;

    [[nodiscard]] std::string param(std::string_view key) const {
        for (const auto& [k, v] : params) if (k == key) return v;
        return {};
    }
};

Line parsed(std::string_view s) {
    Line l;
    size_t at = 0;
    const auto piece = [&](std::string_view until) {
        const size_t begin = at;
        bool quoted = false;
        while (at < s.size() && (quoted || until.find(s[at]) == std::string_view::npos)) quoted ^= s[at++] == '"';
        return s.substr(begin, at - begin);
    };
    const std::string_view name = piece(";:");
    const size_t dot = name.rfind('.');
    l.name = upper(dot == std::string_view::npos ? name : name.substr(dot + 1));
    while (at < s.size() && s[at] == ';') {
        ++at;
        const std::string key = upper(piece("=;:"));
        if (at < s.size() && s[at] == '=') {
            ++at;
            std::string v(piece(";:"));
            std::erase(v, '"');
            l.params.emplace_back(key, std::move(v));
        } else l.params.emplace_back(key == "QUOTED-PRINTABLE" || key == "BASE64" ? "ENCODING" : "TYPE", key);
    }
    if (at < s.size()) l.value = std::string(s.substr(at + 1));
    return l;
}

// "=EC=95=88" → its bytes.
std::string unquoted(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned v = 0;
        if (s[i] == '=' && i + 2 < s.size() && std::from_chars(s.data() + i + 1, s.data() + i + 3, v, 16).ptr == s.data() + i + 3) {
            out += static_cast<char>(v);
            i += 2;
        } else out += s[i];
    }
    return out;
}

bool utf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

// Older phones and programs write Korean in CP949, and often don't say so. What isn't
// that either stays as it was.
void fromKorean(std::string& s) {
    if (utf8(s)) return;
    const iconv_t cd = ::iconv_open("UTF-8", "CP949");
    if (cd == reinterpret_cast<iconv_t>(-1)) return;
    std::string from = s, out(s.size() * 2, '\0');         // (two bytes of it are three)
    char *in = from.data(), *to = out.data();
    size_t left = from.size(), room = out.size();
    if (::iconv(cd, &in, &left, &to, &room) == 0 && left == 0) { out.resize(out.size() - room); s = std::move(out); }
    ::iconv_close(cd);
}

std::vector<Line> lines(std::string_view text) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    std::vector<std::string> joined;
    bool soft = false;                                  // the line before ended in "=": quoted-printable goes on
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (soft) joined.back().append(line);
        else if (!joined.empty() && !line.empty() && (line[0] == ' ' || line[0] == '\t')) joined.back().append(line.substr(1));
        else joined.emplace_back(line);
        std::string& whole = joined.back();
        soft = whole.ends_with('=') && upper(whole.substr(0, whole.find(':'))).find("QUOTED-PRINTABLE") != std::string::npos;
        if (soft) whole.pop_back();
    }
    std::vector<Line> out;
    for (const std::string& s : joined) {
        if (s.empty()) continue;
        Line l = parsed(s);
        if (upper(l.param("ENCODING")) == "QUOTED-PRINTABLE") l.value = unquoted(l.value);
        if (upper(l.param("CHARSET")) != "UTF-8") fromKorean(l.value);
        out.push_back(std::move(l));
    }
    return out;
}

// The value's parts at each `at` that isn't "\;", their "\n", "\," … undone.
std::vector<std::string> parts(const std::string& s, char at) {
    std::vector<std::string> out(1);
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char c = s[++i];
            out.back() += c == 'n' || c == 'N' ? '\n' : c;
        } else if (s[i] == at) out.emplace_back();
        else if (s[i] != '\r') out.back() += s[i];
    }
    return out;
}
std::string plain(const std::string& s) { return parts(s, '\0')[0]; }

std::string trimmed(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

std::string escaped(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '\n') out += "\\n";
        else if (c == '\\' || c == ',' || c == ';') { out += '\\'; out += c; }
        else if (c != '\r') out += c;
    }
    return out;
}

// One line of a file, folded at 75 bytes but not inside a character.
void line(std::string& out, const std::string& s) {
    size_t at = 0, room = 75;
    while (s.size() - at > room) {
        size_t n = room;
        while (n > 1 && (static_cast<unsigned char>(s[at + n]) & 0xC0) == 0x80) --n;
        out.append(s, at, n);
        out += "\r\n ";
        at += n;
        room = 74;
    }
    out.append(s, at);
    out += "\r\n";
}

// ── Times ───────────────────────────────────────────────────────────────────

struct When { int day = kNoDay, minute = 0, raw_day = kNoDay; bool date_only = false; };   // raw_day: where it was written

// The zones a file itself describes (VTIMEZONE), by the names it gives them: Outlook's
// "Eastern Standard Time" is in no list of ours.
struct Change {
    int offset = 0, before = 0;                         // seconds from UTC, from then on and until then
    int day = kNoDay, minute = 0;                       // the first time, by the clocks before it
    int month = 0, weekday = -1, nth = 0;               // each year: month 0 = only that once
    int until = kNoDay;
    [[nodiscard]] int dayIn(int year) const {
        const Date first = dateOf(day);
        const int days = daysIn(year, month);
        if (weekday < 0) return dayOf(year, month, std::min(first.day, days));
        if (nth < 0) return dayOf(year, month, days) - (weekdayOf(dayOf(year, month, days)) - weekday + 7) % 7;
        const int d = 1 + (weekday - weekdayOf(dayOf(year, month, 1)) + 7) % 7 + 7 * (nth - 1);
        return dayOf(year, month, d > days ? d - 7 : d);
    }
};
using Zones = std::map<std::string, std::vector<Change>>;

bool describedOffset(const Zones& zones, const std::string& zone, long long local, int& seconds) {
    const auto it = zones.find(zone);
    if (it == zones.end() || it->second.empty()) return false;
    long long last = 0;
    const Change* now = nullptr;
    const int year = dateOf(static_cast<int>(local / 86400)).year;
    for (const Change& c : it->second) {
        const auto at = [&](int day) {
            const long long t = static_cast<long long>(day) * 86400 + c.minute * 60;
            if (day < c.day || (c.until != kNoDay && day > c.until) || t > local || (now && t <= last)) return;
            last = t;
            now = &c;
        };
        at(c.day);
        if (!c.month) continue;
        const int end = c.until == kNoDay ? year : std::min(year, dateOf(c.until).year);
        for (int y = std::max(1, end - 1); y <= end; ++y) at(c.dayIn(y));
    }
    if (now) { seconds = now->offset; return true; }
    const auto first = std::min_element(it->second.begin(), it->second.end(), [](const Change& a, const Change& b) { return a.day < b.day; });
    seconds = first->before;
    return true;
}

When whenFrom(const std::string& value, const std::string& zone, const Zones* zones = nullptr) {
    When w;
    const std::string v = trimmed(value);
    if (v.size() < 8) return w;
    const std::string_view s = v;
    const int day = dayFrom(std::string(s.substr(0, 4)) + "-" + std::string(s.substr(4, 2)) + "-" + std::string(s.substr(6, 2)));
    if (day == kNoDay) return w;
    w.day = w.raw_day = day;
    if (v.size() < 13 || v[8] != 'T') { w.date_only = true; return w; }
    w.minute = static_cast<int>(intOr(s.substr(9, 2), 0, 23, 0) * 60 + intOr(s.substr(11, 2), 0, 59, 0));
    int offset = 0;
    const long long shown = static_cast<long long>(day) * 86400 + w.minute * 60;
    const bool utc = v.ends_with('Z') || v.ends_with('z');
    if (!utc && (zone.empty() || (!zoneOffset(zone, shown, offset) && !(zones && describedOffset(*zones, zone, shown, offset)))))
        return w;                                                                 // the time here, then
    const std::time_t t = static_cast<std::time_t>(shown - offset);
    std::tm here{};
    if (!::localtime_r(&t, &here)) return w;
    w.day = dayOf(here.tm_year + 1900, here.tm_mon + 1, here.tm_mday);
    w.minute = here.tm_hour * 60 + here.tm_min;
    return w;
}
When whenFrom(const Line& l, const Zones& zones) { return whenFrom(l.value, l.param("TZID"), &zones); }

// "-P1DT2H30M" in minutes; nothing if it isn't a duration.
std::optional<long long> minutesOf(std::string_view s) {
    long long sign = 1, total = 0, n = 0;
    bool digits = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) { sign = s[0] == '-' ? -1 : 1; s.remove_prefix(1); }
    if (s.empty() || s[0] != 'P') return std::nullopt;
    for (const char c : s.substr(1)) {
        if (c >= '0' && c <= '9') { n = std::min(n * 10 + (c - '0'), 1000000LL); digits = true; continue; }
        if (c == 'T') continue;
        if (!digits) return std::nullopt;
        total += c == 'W' ? n * 7 * 1440 : c == 'D' ? n * 1440 : c == 'H' ? n * 60 : c == 'M' ? n : 0;
        n = 0;
        digits = false;
    }
    return sign * total;
}

int weekdayNamed(std::string_view s) {
    static constexpr std::string_view kNames[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
    for (int i = 0; i < 7; ++i) if (s == kNames[i]) return i;
    return -1;
}

// What the rule says, put into the event. False if an Event can't say it.
bool setRule(Event& e, const std::string& value, int raw_day) {
    std::map<std::string, std::string> r;
    for (const std::string& part : parts(upper(value), ';'))
        if (const size_t eq = part.find('='); eq != std::string::npos) r[part.substr(0, eq)] = part.substr(eq + 1);
    const auto has = [&r](const char* k) { return r.count(k) != 0; };
    const std::string freq = r["FREQ"];
    Event x = e;
    x.repeat = freq == "DAILY" ? Repeat::Daily : freq == "WEEKLY" ? Repeat::Weekly : freq == "MONTHLY" ? Repeat::Monthly
             : freq == "YEARLY" ? Repeat::Yearly : Repeat::Never;
    if (x.repeat == Repeat::Never || has("BYWEEKNO") || has("BYYEARDAY") || has("BYHOUR") || has("BYMINUTE") || has("BYSECOND")) return false;
    if (has("INTERVAL")) { x.every = static_cast<int>(intOr(r["INTERVAL"], 1, 1000, 0)); if (!x.every) return false; }
    const Date on = dateOf(raw_day);
    if (has("BYMONTH") && (x.repeat != Repeat::Yearly || r["BYMONTH"] != std::to_string(on.month))) return false;
    if (has("BYMONTHDAY") && (x.repeat < Repeat::Monthly || r["BYMONTHDAY"] != std::to_string(on.day))) return false;
    if (has("BYDAY")) {
        int nth = 0;
        uint8_t days = 0;
        for (const std::string& d : parts(r["BYDAY"], ',')) {
            if (d.size() < 2) return false;
            const int w = weekdayNamed(std::string_view(d).substr(d.size() - 2));
            if (w < 0) return false;
            if (d.size() > 2) {
                nth = static_cast<int>(intOr(std::string_view(d).substr(d[0] == '+' ? 1 : 0, d.size() - 2 - (d[0] == '+')), -1, 5, 0));
                if (!nth) return false;
            }
            days |= static_cast<uint8_t>(1u << w);
        }
        const bool one = (days & (days - 1)) == 0;
        if (x.repeat == Repeat::Daily && x.every == 1 && !nth) x.repeat = Repeat::Weekly;      // "daily, on these days"
        if (x.repeat == Repeat::Weekly) {
            if (nth || has("BYSETPOS")) return false;
            x.weekdays = days;
            // (Google's in the US begin on Sunday. It's nothing to a rule of every week, or of one day.)
            if (x.every > 1 && !one)
                if (const int w = weekdayNamed(r["WKST"]); w >= 0) x.week_from = w;
        } else if (x.repeat == Repeat::Monthly) {
            if (has("BYSETPOS")) nth = static_cast<int>(intOr(r["BYSETPOS"], -1, 5, 0));
            if (!one || !nth || days != 1u << weekdayOf(raw_day) || has("BYMONTHDAY")) return false;
            x.nth = nth;
        } else return false;
    } else if (has("BYSETPOS")) return false;
    // The days are those where it was written; here it can be a day later or earlier.
    if (const int by = e.day - raw_day; by != 0) {
        const int r7 = (by % 7 + 7) % 7;
        x.weekdays = static_cast<uint8_t>((x.weekdays << r7 | x.weekdays >> (7 - r7)) & 127);
        if (x.every > 1 && (x.weekdays & (x.weekdays - 1))) x.week_from = (x.week_from + r7) % 7;   // (its weeks' edge too)
        if (x.nth) return false;
        // The 31st there is the 1st here, and not every month has a 31st: only a day that's
        // the same number of days from the 1st in each of them can be said.
        const Date here = dateOf(e.day);
        const bool other_month = here.month != on.month;
        if (x.repeat == Repeat::Monthly && (other_month || on.day > 28 || here.day > 28)) return false;
        if (x.repeat == Repeat::Yearly && ((on.month == 2 && on.day == 29) || (here.month == 2 && here.day == 29) ||
                                           (other_month && on.month + here.month == 5))) return false;    // (February and March)
    }
    if (has("UNTIL")) {
        const When w = whenFrom(r["UNTIL"], {});
        if (w.day == kNoDay) return false;
        x.until = w.day;
        if (!w.date_only && !x.all_day && w.minute < x.start) --x.until;     // (over before that day's)
    } else if (has("COUNT")) {
        const int n = static_cast<int>(intOr(r["COUNT"], 1, 100000, 0));
        if (!n) return false;
        x.until = dayOfCount(x, n);
    }
    e = x;
    return true;
}

std::string labelFrom(const Line& l, bool phone) {
    std::string all;
    for (const auto& [k, v] : l.params) if (k == "TYPE") all += "," + upper(v) + ",";
    const auto is = [&all](const char* t) { return all.find(t) != std::string::npos; };
    if (phone && is("FAX")) return "Fax";
    if (phone && (is("CELL") || is("IPHONE") || is("MOBILE"))) return "Mobile";
    return is("HOME") ? "Home" : is("WORK") ? "Work" : phone ? "Phone" : "Email";
}

}  // namespace

bool zoneOffset(const std::string& zone, long long local, int& seconds) {
    if (zone.empty() || zone[0] == '/' || zone.find("..") != std::string::npos) return false;
    for (const char c : zone) if (!std::isalnum(static_cast<unsigned char>(c)) && !std::strchr("/_+-", c)) return false;
    static std::map<std::string, std::optional<std::string>> kept;        // (the callers hold a lock; a handful of zones)
    if (kept.size() > 600) kept.clear();
    const auto it = kept.try_emplace(zone).first;
    if (!it->second) it->second = userfiles::readFile("/usr/share/zoneinfo/" + zone).value_or("");
    const std::string& f = *it->second;                                   // RFC 9636: two blocks, the second with 64-bit times
    const auto num = [&f](size_t at, int n) {
        uint64_t v = 0;
        for (int i = 0; i < n; ++i) v = v << 8 | static_cast<uint8_t>(f[at + static_cast<size_t>(i)]);
        return n == 8 ? static_cast<int64_t>(v) : static_cast<int64_t>(static_cast<int32_t>(v));
    };
    if (f.size() < 44 || f.compare(0, 4, "TZif") != 0 || f[4] < '2') return false;
    const auto count = [&](size_t block, int i) { return static_cast<size_t>(static_cast<uint32_t>(num(block + 20 + 4 * static_cast<size_t>(i), 4))); };
    // isut, isstd, leap, time, type, char
    const size_t skip = 44 + count(0, 3) * 5 + count(0, 4) * 6 + count(0, 5) + count(0, 2) * 8 + count(0, 1) + count(0, 0);
    if (skip > f.size() || f.size() - skip < 44) return false;
    const size_t times = count(skip, 3), types = count(skip, 4), begin = skip + 44;
    if (times > 100000 || types == 0 || types > 256 || begin + times * 9 + types * 6 > f.size()) return false;
    const auto offsetOf = [&](size_t type) { return type < types ? static_cast<int>(num(begin + times * 9 + type * 6, 4)) : 0; };
    seconds = offsetOf(0);
    for (size_t i = 0; i < times; ++i) {
        // (A change counts from the moment the clocks before it show.)
        if (num(begin + i * 8, 8) + seconds > local) break;
        seconds = offsetOf(static_cast<uint8_t>(f[begin + times * 8 + i]));
    }
    return true;
}

// ── .ics ────────────────────────────────────────────────────────────────────

namespace {
Zones zonesIn(const std::vector<Line>& all) {
    // "-0500", "+053000"
    const auto offset = [](const std::string& value) {
        const std::string v = trimmed(value);
        if (v.size() < 5 || (v[0] != '+' && v[0] != '-')) return 0;
        const std::string_view s = v;
        const int n = static_cast<int>(intOr(s.substr(1, 2), 0, 23, 0) * 3600 + intOr(s.substr(3, 2), 0, 59, 0) * 60);
        return v[0] == '-' ? -n : n;
    };
    Zones out;
    std::string id;
    std::vector<Change> some;
    bool zone = false, change = false;
    Change c;
    std::map<std::string, std::string> rule;
    for (const Line& l : all) {
        const std::string what = l.name == "BEGIN" || l.name == "END" ? upper(trimmed(l.value)) : "";
        const bool begins = l.name == "BEGIN";
        if (what == "VTIMEZONE") {
            if (!begins && zone && !id.empty() && out.size() < 600) out[id] = some;
            zone = begins;
            change = false;
            id.clear();
            some.clear();
        } else if (zone && (what == "STANDARD" || what == "DAYLIGHT")) {
            if (!begins && change && c.day != kNoDay && some.size() < 1000) {
                if (rule["FREQ"] == "YEARLY") {
                    const Date first = dateOf(c.day);
                    c.month = static_cast<int>(intOr(rule["BYMONTH"], 1, 12, first.month));
                    if (const std::string& d = rule["BYDAY"]; d.size() >= 2) {
                        c.weekday = weekdayNamed(std::string_view(d).substr(d.size() - 2));
                        c.nth = static_cast<int>(intOr(std::string_view(d).substr(d[0] == '+', d.size() - 2 - (d[0] == '+')), -1, 5, 0));
                        if (!c.nth) c.nth = (first.day - 1) / 7 + 1;
                    }
                    if (const std::string& u = rule["UNTIL"]; !u.empty()) c.until = whenFrom(u.substr(0, 8), {}).day;
                }
                some.push_back(c);
            }
            change = begins;
            c = Change{};
            rule.clear();
        } else if (zone && !change && l.name == "TZID") id = trimmed(l.value);
        else if (change && l.name == "TZOFFSETTO") c.offset = offset(l.value);
        else if (change && l.name == "TZOFFSETFROM") c.before = offset(l.value);
        else if (change && l.name == "DTSTART") { const When w = whenFrom(l.value, {}); c.day = w.day; c.minute = w.minute; }
        else if (change && l.name == "RRULE") {
            for (const std::string& part : parts(upper(l.value), ';'))
                if (const size_t eq = part.find('='); eq != std::string::npos) rule[trimmed(part.substr(0, eq))] = trimmed(part.substr(eq + 1));
        }
    }
    return out;
}
}  // namespace

Ics readIcs(std::string_view text) {
    Ics out;
    std::vector<Line> all = lines(text);
    const Zones zones = zonesIn(all);
    struct Moved { std::string uid; int day; };
    std::vector<Moved> moved;                               // a day of a series that is an event of its own
    std::vector<Line> in_event;
    int alarm = 0;
    bool event = false;
    for (Line& l : all) {
        const std::string what = l.name == "BEGIN" || l.name == "END" ? upper(trimmed(l.value)) : "";
        if (what == "VEVENT" && l.name == "BEGIN") { event = true; alarm = 0; in_event.clear(); continue; }
        if (!event) continue;
        if (what == "VALARM") { alarm += l.name == "BEGIN" ? 1 : -1; continue; }
        if (what != "VEVENT") {
            if (alarm > 0 && l.name != "TRIGGER") continue;
            in_event.push_back(std::move(l));
            continue;
        }
        event = false;

        Event e;
        When from, to, replaces;
        std::string rule;
        bool cancelled = false, fits = true, more_dates = false;
        std::optional<long long> length;
        std::vector<int> skipped;
        for (const Line& p : in_event) {
            if (p.name == "SUMMARY") e.title = cut(plain(p.value), kMostTitle);
            else if (p.name == "DESCRIPTION") e.notes = cut(plain(p.value), kMostDescription);
            else if (p.name == "LOCATION") e.place = cut(plain(p.value), kMostPlace);
            else if (p.name == "UID") e.uid = cut(trimmed(p.value), 250);
            else if (p.name == "DTSTART") from = whenFrom(p, zones);
            else if (p.name == "DTEND") to = whenFrom(p, zones);
            else if (p.name == "DURATION") length = minutesOf(trimmed(p.value));
            else if (p.name == "RRULE") { more_dates |= !rule.empty(); rule = p.value; }
            else if (p.name == "RDATE" || p.name == "EXRULE") more_dates = true;
            else if (p.name == "RECURRENCE-ID") replaces = whenFrom(p, zones);
            else if (p.name == "STATUS") cancelled = upper(trimmed(p.value)) == "CANCELLED";
            else if (p.name == "EXDATE") {
                for (const std::string& d : parts(p.value, ','))
                    if (const When w = whenFrom(d, p.param("TZID"), &zones); w.day != kNoDay) skipped.push_back(w.day);
            } else if (p.name == "TRIGGER" && !e.reminder) {
                if (const auto m = minutesOf(trimmed(p.value)); m && *m < 0) e.reminder = static_cast<int>(std::min<long long>(-*m, kMostReminder));
                else if (m && *m == 0) e.remind_at_start = true;
            }
        }
        if (replaces.day != kNoDay && !e.uid.empty()) {
            moved.push_back({e.uid, replaces.day});
            e.uid += "/" + dayText(replaces.day);
        }
        if (cancelled || from.day == kNoDay) continue;
        if (trimmed(e.title).empty()) e.title = "Untitled";
        e.day = from.day;
        e.all_day = from.date_only;
        if (e.all_day) {
            e.start = 0;
            e.end = 0;
            const long long days = to.day != kNoDay ? to.day - from.day : length ? *length / 1440 : 1;
            fits = days <= 1;                                // (the end is the day after the last)
        } else {
            e.start = from.minute;
            long long mins = to.day != kNoDay && !to.date_only ? (to.day - from.day) * 1440LL + to.minute - from.minute : length.value_or(0);
            if (mins < 0) mins = 0;
            if (mins >= 1440) { fits = false; mins = std::max(0, 1439 - e.start); }
            e.end = static_cast<int>((e.start + mins) % 1440);
        }
        if (!rule.empty()) fits &= setRule(e, rule, from.raw_day);
        if (e.repeat != Repeat::Never) {
            std::sort(skipped.begin(), skipped.end());
            e.skipped = std::move(skipped);
        }
        out.simplified += !fits || more_dates;
        out.events.push_back(std::move(e));
    }
    for (const Moved& m : moved)
        for (Event& e : out.events)
            if (e.uid == m.uid && e.repeat != Repeat::Never && !std::binary_search(e.skipped.begin(), e.skipped.end(), m.day))
                e.skipped.insert(std::upper_bound(e.skipped.begin(), e.skipped.end(), m.day), m.day);
    return out;
}

std::string writeIcs(const std::vector<Event>& events) {
    static constexpr const char* kDay[] = {"SU", "MO", "TU", "WE", "TH", "FR", "SA"};
    const auto date = [](int day) { std::string s = dayText(day); std::erase(s, '-'); return s; };
    const auto at = [&date](int day, int minute) {
        char b[16];
        std::snprintf(b, sizeof(b), "T%02d%02d00", minute / 60, minute % 60);
        return date(day) + b;
    };
    char now[24]{};
    const std::time_t t = std::time(nullptr);
    std::tm utc{};
    if (::gmtime_r(&t, &utc)) std::strftime(now, sizeof(now), "%Y%m%dT%H%M%SZ", &utc);

    std::string out;
    line(out, "BEGIN:VCALENDAR");
    line(out, "VERSION:2.0");
    line(out, "PRODID:-//FreeBSD-X//Calendar//EN");
    for (const Event& e : events) {
        line(out, "BEGIN:VEVENT");
        line(out, "UID:" + (e.uid.empty() ? "event-" + std::to_string(e.id) : e.uid));
        line(out, std::string("DTSTAMP:") + now);
        line(out, "SUMMARY:" + escaped(e.title));
        // (Without a zone: at that time wherever it's read, as it is here.)
        if (e.all_day) {
            line(out, "DTSTART;VALUE=DATE:" + date(e.day));
            line(out, "DTEND;VALUE=DATE:" + date(e.day + 1));
        } else {
            line(out, "DTSTART:" + at(e.day, e.start));
            line(out, "DTEND:" + at(e.day + (e.end < e.start), e.end));
        }
        if (!e.place.empty()) line(out, "LOCATION:" + escaped(e.place));
        if (!e.notes.empty()) line(out, "DESCRIPTION:" + escaped(e.notes));
        if (e.repeat != Repeat::Never) {
            static constexpr const char* kFreq[] = {"", "DAILY", "WEEKLY", "MONTHLY", "YEARLY"};
            std::string r = std::string("RRULE:FREQ=") + kFreq[static_cast<int>(e.repeat)];
            if (e.every > 1) r += ";INTERVAL=" + std::to_string(e.every);
            if (e.repeat == Repeat::Weekly && e.weekdays) {
                std::string on;
                for (int i = 1; i <= 7; ++i) if (e.weekdays >> (i % 7) & 1) on += (on.empty() ? "" : ",") + std::string(kDay[i % 7]);
                r += ";BYDAY=" + on;
                if (e.week_from != 1) r += std::string(";WKST=") + kDay[e.week_from];
            }
            if (e.repeat == Repeat::Monthly && e.nth) r += ";BYDAY=" + std::to_string(e.nth) + kDay[weekdayOf(e.day)];
            if (e.until != kNoDay) r += ";UNTIL=" + (e.all_day ? date(e.until) : date(e.until) + "T235959");
            line(out, r);
            for (const int d : e.skipped) line(out, e.all_day ? "EXDATE;VALUE=DATE:" + date(d) : "EXDATE:" + at(d, e.start));
        }
        if (reminds(e)) {
            line(out, "BEGIN:VALARM");
            line(out, "ACTION:DISPLAY");
            line(out, "DESCRIPTION:" + escaped(e.title));
            line(out, e.reminder ? "TRIGGER:-PT" + std::to_string(e.reminder) + "M" : std::string("TRIGGER:PT0M"));
            line(out, "END:VALARM");
        }
        line(out, "END:VEVENT");
    }
    line(out, "END:VCALENDAR");
    return out;
}

// ── .vcf ────────────────────────────────────────────────────────────────────

std::vector<Contact> readVcf(std::string_view text) {
    std::vector<Contact> out;
    Contact c;
    std::string full_name;
    int depth = 0;                                          // (a card can have another in it)
    for (const Line& l : lines(text)) {
        const bool card = upper(trimmed(l.value)) == "VCARD";
        if (l.name == "BEGIN" && card) {
            if (++depth == 1) { c = Contact{}; full_name.clear(); }
            continue;
        }
        if (l.name == "END" && card && depth > 0) {
            if (--depth > 0) continue;
            // (One without a name is called by its number or address: that's no name.)
            const auto calledBy = [&full_name](const std::vector<Contact::Labelled>& some) {
                return std::any_of(some.begin(), some.end(), [&](const auto& x) { return x.second == full_name; });
            };
            if (c.first.empty() && c.last.empty() && full_name != c.organization && !calledBy(c.phones) && !calledBy(c.emails)) {
                const size_t space = full_name.find(' ');
                c.first = cut(full_name.substr(0, space), kMostName);
                if (space != std::string::npos) c.last = cut(trimmed(full_name.substr(space)), kMostName);
            }
            if (!c.name().empty()) out.push_back(c);
            continue;
        }
        if (depth != 1) continue;
        const auto value = [&] {
            std::string v = trimmed(plain(l.value));
            for (const char* scheme : {"tel:", "mailto:"})
                if (upper(v.substr(0, std::strlen(scheme))) == upper(scheme)) v.erase(0, std::strlen(scheme));
            return cut(v, kMostValue);
        };
        if (l.name == "FN") full_name = trimmed(plain(l.value));
        else if (l.name == "N") {
            const auto n = parts(l.value, ';');
            c.last = cut(trimmed(n[0]), kMostName);
            std::string first = n.size() > 1 ? trimmed(n[1]) : "";
            if (n.size() > 2 && !trimmed(n[2]).empty()) first += (first.empty() ? "" : " ") + trimmed(n[2]);
            c.first = cut(first, kMostName);
        } else if (l.name == "TEL" || l.name == "EMAIL") {
            auto& to = l.name == "TEL" ? c.phones : c.emails;
            if (const std::string v = value(); !v.empty() && to.size() < kMostValues) to.emplace_back(labelFrom(l, l.name == "TEL"), v);
        } else if (l.name == "ORG") c.organization = cut(trimmed(parts(l.value, ';')[0]), kMostName);
        else if (l.name == "ADR" && c.address.empty()) {
            // Post box, more, street, city, region, code, country.
            auto a = parts(l.value, ';');
            a.resize(7);
            for (std::string& s : a) s = trimmed(s);
            const auto joined = [](std::initializer_list<const std::string*> some, const char* with) {
                std::string s;
                for (const std::string* x : some) if (!x->empty()) s += (s.empty() ? "" : with) + *x;
                return s;
            };
            const std::string town = joined({&a[3], &a[4], &a[5]}, " ");
            c.address = cut(joined({&a[0], &a[2], &a[1], &town, &a[6]}, "\n"), kMostPlace);
        } else if (l.name == "BDAY") {
            std::string v = trimmed(l.value);
            if (const size_t t = v.find('T'); t != std::string::npos) v.resize(t);
            const std::string without = l.param("X-APPLE-OMIT-YEAR");
            if (setBirthday(c, v) && !without.empty() && std::to_string(c.birth_year) == without) c.birth_year = 0;
        } else if (l.name == "NOTE") c.notes = cut(plain(l.value), kMostDescription);
        else if (l.name == "UID") c.uid = cut(trimmed(l.value), 250);
    }
    return out;
}

std::string writeVcf(const std::vector<Contact>& contacts) {
    std::string out;
    for (const Contact& c : contacts) {
        line(out, "BEGIN:VCARD");
        line(out, "VERSION:3.0");
        line(out, "N:" + escaped(c.last) + ";" + escaped(c.first) + ";;;");
        line(out, "FN:" + escaped(c.name()));
        if (!c.organization.empty()) line(out, "ORG:" + escaped(c.organization));
        const auto type = [](const std::string& label) {
            const std::string l = upper(label);
            return std::string(l == "MOBILE" ? ";TYPE=CELL" : l == "HOME" ? ";TYPE=HOME" : l == "WORK" ? ";TYPE=WORK" : l == "FAX" ? ";TYPE=FAX" : "");
        };
        for (const auto& [label, v] : c.phones) line(out, "TEL" + type(label) + ":" + escaped(v));
        for (const auto& [label, v] : c.emails) line(out, "EMAIL" + type(label) + ":" + escaped(v));
        if (!c.address.empty()) line(out, "ADR:;;" + escaped(c.address) + ";;;;");
        if (c.birth_month) line(out, "BDAY:" + birthdayText(c));
        if (!c.notes.empty()) line(out, "NOTE:" + escaped(c.notes));
        line(out, "UID:" + (c.uid.empty() ? "contact-" + std::to_string(c.id) : c.uid));
        line(out, "END:VCARD");
    }
    return out;
}

}  // namespace fbx::xserver::formats
