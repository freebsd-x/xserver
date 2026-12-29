#include "xserver/clock_rules.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace fbx::xserver::clockrules {

int64_t nextAlarm(int minute, uint8_t days, int64_t after) {
    const std::time_t t = after;
    std::tm now{};
    if (!::localtime_r(&t, &now)) return 0;
    for (int d = 0; d < 9; ++d) {
        std::tm at{};
        at.tm_year = now.tm_year;
        at.tm_mon = now.tm_mon;
        at.tm_mday = now.tm_mday + d;
        at.tm_hour = minute / 60;
        at.tm_min = minute % 60;
        at.tm_isdst = -1;                               // (an hour that's skipped in spring is the next one)
        const std::time_t when = std::mktime(&at);
        if (when == static_cast<std::time_t>(-1) || when <= after) continue;
        if (!days || (days >> ((at.tm_wday + 6) % 7) & 1)) return when;
    }
    return 0;
}

Item* Clock::find(uint32_t id) {
    const auto it = std::find_if(items_.begin(), items_.end(), [id](const Item& i) { return i.id == id; });
    return id && it != items_.end() ? &*it : nullptr;
}

const Item* Clock::ringing() const {
    const Item* first = nullptr;
    for (const auto& i : items_) if (i.since && (!first || i.since < first->since)) first = &i;
    return first;
}
size_t Clock::ringingCount() const { return static_cast<size_t>(std::count_if(items_.begin(), items_.end(), [](const Item& i) { return i.since != 0; })); }

uint32_t Clock::set(Item n, int64_t now) {
    Item* old = find(n.id);
    if ((n.id && !old) || (!old && items_.size() >= kMost)) return 0;
    if (old && old->timer != n.timer) return 0;
    n.minute = std::clamp(n.minute, 0, 1439);
    n.days &= 0x7f;
    n.length = std::clamp(n.length, 1, kLongest);
    n.left = n.length;
    n.snooze = n.since = n.next = 0;
    if (n.timer) n.on = false;
    else if (n.on) n.next = nextAlarm(n.minute, n.days, now);
    for (char& c : n.label) if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    if (old) { *old = n; return n.id; }
    n.id = ++last_id_;
    items_.push_back(n);
    return n.id;
}
bool Clock::remove(uint32_t id) { return std::erase_if(items_, [id](const Item& i) { return i.id == id; }) > 0; }

bool Clock::start(uint32_t id, int64_t now) {
    Item* i = find(id);
    if (!i || (i->timer && i->on)) return false;
    i->since = i->snooze = 0;
    if (i->timer && i->left <= 0) i->left = i->length;
    i->next = i->timer ? now + i->left : nextAlarm(i->minute, i->days, now);
    i->on = true;
    return true;
}
bool Clock::pause(uint32_t id, int64_t now) {
    Item* i = find(id);
    if (!i || !i->timer || !i->on) return false;
    i->left = static_cast<int>(std::clamp<int64_t>(i->next - now, 1, i->length));
    i->on = false;
    i->next = 0;
    return true;
}
bool Clock::reset(uint32_t id) {
    Item* i = find(id);
    if (!i || !i->timer) return false;
    i->on = false;
    i->next = i->snooze = i->since = 0;
    i->left = i->length;
    return true;
}
bool Clock::snooze(uint32_t id, int64_t now) {
    Item* i = find(id);
    if (!i || !i->since) return false;
    i->since = 0;
    i->snooze = now + kSnoozeMinutes * 60;
    return true;
}
bool Clock::stop(uint32_t id) {                         // also a snooze: it doesn't ring again
    Item* i = find(id);
    if (!i || (!i->since && !i->snooze)) return false;
    i->since = i->snooze = 0;
    return true;
}

std::vector<Happened> Clock::tick(int64_t now) {
    std::vector<Happened> out;
    moved_ = false;
    // The clock was set back: the alarms are at their times by the new one.
    if (last_ && now < last_ - 60) {
        moved_ = !items_.empty();
        for (auto& i : items_) {
            if (!i.timer && i.on) i.next = nextAlarm(i.minute, i.days, now);
            if (i.timer && i.on) i.next = std::min(i.next, now + i.length);
            if (i.snooze) i.snooze = std::min(i.snooze, now + kSnoozeMinutes * 60);
            if (i.since) i.since = now;
        }
    }
    last_ = now;
    // Another time zone: seven o'clock is seven there. (One that's due now rings.)
    for (auto& i : items_) {
        if (i.timer || !i.on || i.next <= now) continue;
        const std::time_t t = i.next;
        std::tm at{};
        if (!::localtime_r(&t, &at) || at.tm_hour * 60 + at.tm_min == i.minute) continue;
        const int64_t next = nextAlarm(i.minute, i.days, now);      // (in spring's missing hour: the same again)
        if (next && next != i.next) { i.next = next; moved_ = true; }
    }
    for (auto& i : items_) {
        if (i.since && now - i.since >= kRingsFor) {
            out.push_back({Happened::GaveUp, i, i.since});
            i.since = 0;
        }
        const int64_t due = i.due();
        if (!due || due > now || (!i.on && !i.snooze)) continue;
        const bool again = i.snooze != 0;
        i.snooze = 0;
        if (!again || (i.next && i.next <= now)) {
            if (i.timer) { i.on = false; i.next = 0; i.left = i.length; }
            else if (i.days) i.next = nextAlarm(i.minute, i.days, now);
            else { i.on = false; i.next = 0; }
        }
        if (now - due > kLate) { out.push_back({Happened::Missed, i, due}); continue; }
        if (!i.since) i.since = now;
        out.push_back({Happened::Rings, i, due});
    }
    return out;
}

// clock 1
// id kind on days minute length left next snooze label
std::string Clock::text() const {
    std::ostringstream s;
    s << "clock 1\n";
    for (const auto& i : items_) {
        // (One that rings now: begun again, it would ring on.)
        s << i.id << ' ' << i.timer << ' ' << i.on << ' ' << static_cast<int>(i.days) << ' ' << i.minute << ' ' << i.length << ' ' << i.left << ' ' << i.next << ' '
          << (i.since ? i.since : i.snooze) << ' ' << i.label << '\n';
    }
    return s.str();
}

bool Clock::read(const std::string& text, int64_t now) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line != "clock 1") return false;
    items_.clear();
    last_id_ = 0;
    while (std::getline(in, line) && items_.size() < kMost) {
        std::istringstream l(line);
        Item i;
        int days = 0;
        if (!(l >> i.id >> i.timer >> i.on >> days >> i.minute >> i.length >> i.left >> i.next >> i.snooze) || !i.id || find(i.id)) continue;
        l.get();
        std::getline(l, i.label);
        if (i.minute < 0 || i.minute > 1439 || days < 0 || days > 127 || i.length < 0 || i.length > kLongest || i.next < 0 || i.snooze < 0) continue;
        if (i.timer && (i.length < 1 || i.left < 1 || i.left > i.length)) continue;
        i.days = static_cast<uint8_t>(days);
        if (i.on && !i.next) i.next = i.timer ? now + i.left : nextAlarm(i.minute, i.days, now);
        last_id_ = std::max(last_id_, i.id);
        items_.push_back(std::move(i));
    }
    return true;
}

std::vector<int16_t> ring(uint32_t volume_pct, uint32_t rate) {
    std::vector<int16_t> pcm(rate * 8 / 10, 0);
    const double amp = 0.5 * 32767.0 * std::min(volume_pct, 100u) / 100.0;
    for (int n = 0; n < 4; ++n) {                       // four quick notes, and a rest
        const auto first = static_cast<size_t>(n * 0.13 * rate), count = static_cast<size_t>(0.1 * rate);
        for (size_t i = 0; i < count && first + i < pcm.size(); ++i) {
            const double t = static_cast<double>(i) / rate, edge = std::min({1.0, t / 0.005, (0.1 - t) / 0.01});
            const double v = std::sin(2 * M_PI * 988.0 * t) + 0.4 * std::sin(2 * M_PI * 1976.0 * t);
            pcm[first + i] = static_cast<int16_t>(amp * edge * v / 1.4);
        }
    }
    return pcm;
}

}  // namespace fbx::xserver::clockrules
