#pragma once
// When alarms and timers ring (com.freebsdx.Clock). No clock, no disk and no sound in
// here: it's told the time, and says what there is to do.

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace fbx::xserver::clockrules {

constexpr int     kSnoozeMinutes = 10;
constexpr int64_t kRingsFor = 5 * 60;       // then it gives up
constexpr int64_t kLate = 2 * 60;           // later than that (the computer was asleep, or off) it doesn't ring
constexpr size_t  kMost = 100;
constexpr int     kLongest = 100 * 3600;    // a timer

struct Item {
    uint32_t    id = 0;
    bool        timer = false;
    bool        on = false;
    uint8_t     days = 0;                   // 1 Monday … 64 Sunday; 0: once
    int         minute = 0;                 // alarm: of the day
    int         length = 0, left = 0;       // timer: seconds; left: while it isn't running
    int64_t     next = 0;                   // 0: it won't ring
    int64_t     snooze = 0;                 // rings again then
    int64_t     since = 0;                  // ringing since; not kept
    std::string label;

    [[nodiscard]] int64_t due() const { return snooze ? snooze : next; }
};

// The first such time after `after`, by this computer's calendar.
int64_t nextAlarm(int minute, uint8_t days, int64_t after);

struct Happened { enum What : uint8_t { Rings, Missed, GaveUp } what; Item item; int64_t when; };

class Clock {
public:
    [[nodiscard]] const std::vector<Item>& items() const { return items_; }
    [[nodiscard]] const Item* ringing() const;                     // the one that has rung longest
    [[nodiscard]] size_t ringingCount() const;

    // 0 if there's no room, or no such id. A timer set anew is at its full length, and not running.
    uint32_t set(Item item, int64_t now);
    bool remove(uint32_t id);
    bool start(uint32_t id, int64_t now);                          // a timer, or on again
    bool pause(uint32_t id, int64_t now);
    bool reset(uint32_t id);
    bool snooze(uint32_t id, int64_t now);
    bool stop(uint32_t id);
    // Each second or so.
    std::vector<Happened> tick(int64_t now);
    // Whether the last tick put alarms at other moments: the clock was set back, or shows another zone's time.
    [[nodiscard]] bool moved() const { return moved_; }

    // As it's kept; lines that make no sense are left out. False: that's no such file.
    [[nodiscard]] std::string text() const;
    bool read(const std::string& text, int64_t now);

private:
    Item* find(uint32_t id);
    std::vector<Item> items_;
    uint32_t last_id_ = 0;
    int64_t  last_ = 0;
    bool     moved_ = false;
};

// What the alarm sounds like: 16-bit mono, less than a second, again and again.
std::vector<int16_t> ring(uint32_t volume_pct, uint32_t rate = 48000);

}  // namespace fbx::xserver::clockrules
