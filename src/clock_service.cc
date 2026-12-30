#include "xserver/clock_service.h"
#include "xkit/clock_text.h"
#include "xkit/translator.h"
#include "shared/app_data.h"

#include "shared/logger.h"
#include "xserver/clock_rules.h"
#include "xserver/config_service.h"
#include "xserver/idle_service.h"
#include "xserver/notif_services.h"
#include "xserver/notification_service.h"
#include "xserver/safe_store.h"
#include "xserver/xbus_reply.h"

#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace fbx::xserver {

using namespace shared;
using clockrules::Happened;
using clockrules::Item;

namespace {

constexpr const char* kName = "com.freebsdx.Clock";
clockrules::Clock g_clock;
bool g_readable = true;                 // not: what's on the disk isn't written over

std::string path() { return fbx::shared::appdata::data("com.freebsdx.clock", "clock"); }

template <size_t N>
void put(char (&to)[N], const std::string& s) {
    size_t n = std::min(s.size(), N - 1);
    while (n < s.size() && n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    std::memcpy(to, s.data(), n);
}

ClockItem wire(const Item& i) {
    ClockItem w{};
    w.id_ = i.id;
    w.kind_ = i.timer ? ClockKind::Timer : ClockKind::Alarm;
    w.on_ = i.on ? 1 : 0;
    w.days_ = i.days;
    w.ringing_ = i.since ? 1 : 0;
    w.minute_ = i.minute;
    w.length_ = i.length;
    w.left_ = i.left;
    w.next_ = i.due();
    w.snoozed_ = i.snooze ? 1 : 0;
    put(w.label_, i.label);
    return w;
}

void changed() {
    if (g_readable) safestore::write(path(), g_clock.text());
    svc::broadcast<char>(kName, static_cast<uint32_t>(ClockOpcode::Changed), nullptr);
}

std::string called(const Item& i, int64_t when) {
    std::time_t t = when;
    std::tm tm{};
    std::string at;                                 // (as the taskbar's clock says it)
    if (::localtime_r(&t, &tm)) at = xkit::clockText(tm.tm_hour * 60 + tm.tm_min, ConfigService::get("clock.hour12", "1") != "0");
    return at + (i.label.empty() ? std::string{} : " · " + i.label);
}

ClockReply no(const std::string& why) { ClockReply r{}; put(r.text_, why); return r; }

}  // namespace

void ClockService::init() noexcept try {
    g_clock = {};                                   // (again, after a reset: as new)
    const auto text = safestore::load(path(), "", {});
    const bool none = text && text->empty();
    g_readable = none || (text && g_clock.read(*text, std::time(nullptr)));
    if (!g_readable) LOG_ERROR("Clock: {} can't be read; it stays as it is", path());
} catch (...) { g_readable = false; }

void ClockService::tick() noexcept try {
    const auto now = std::time(nullptr);
    const auto happened = g_clock.tick(now);
    for (const auto& h : happened) {
        LOG_INFO("Clock: {} {} {}", h.item.timer ? "timer" : "alarm", h.item.id, h.what == Happened::Rings ? "rings" : h.what == Happened::Missed ? "was missed" : "gave up");
        if (h.what == Happened::Rings) continue;
        NotificationPayload p{};
        p.timeout_ms_ = 0;
        put(p.title_, xkit::tr(h.item.timer ? "A timer ended" : "Missed alarm"));
        put(p.message_, called(h.item, h.when));
        put(p.app_name_, "Clock");
        NotificationService::post(p, "com.freebsdx.clock", h.item.timer ? "timers" : "alarms");
    }
    if (g_clock.ringing()) {
        (void)IdleService::noteInput("an alarm rings");   // the screen lights up, and stays so
        NotifSoundService::playAlarm();
    }
    if (!happened.empty() || g_clock.moved()) changed();
} catch (...) {}

void ClockService::handleMessage(const XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept try {
    if (!client) return;
    const auto now = std::time(nullptr);
    ClockReply r{};
    switch (static_cast<ClockOpcode>(msg.opcode_)) {
    case ClockOpcode::List: {
        std::string all;
        for (const auto& i : g_clock.items()) {
            const ClockItem w = wire(i);
            all.append(reinterpret_cast<const char*>(&w), sizeof(w));
        }
        const UniqueFd fd(::memfd_create("clock", MFD_CLOEXEC));
        if (!fd.isValid() || ::pwrite(fd.get(), all.data(), all.size(), 0) != static_cast<ssize_t>(all.size())) { svc::sendReply(client, msg, no("There isn't enough memory.")); return; }
        r.ok_ = 1;
        r.count_ = static_cast<uint32_t>(g_clock.items().size());
        svc::sendReply(client, msg, r, fd.get());
        return;
    }
    case ClockOpcode::Ringing: {
        ClockRinging q{};
        q.count_ = static_cast<uint32_t>(g_clock.ringingCount());
        q.snooze_ = clockrules::kSnoozeMinutes;
        if (const Item* i = g_clock.ringing()) q.first_ = wire(*i);
        svc::sendReply(client, msg, q);
        return;
    }
    case ClockOpcode::Set: {
        ClockItem w{};
        std::memcpy(&w, msg.payload_, sizeof(w));
        w.label_[sizeof(w.label_) - 1] = '\0';
        Item i;
        i.id = w.id_;
        i.timer = w.kind_ == ClockKind::Timer;
        i.on = w.on_ != 0;
        i.days = w.days_;
        i.minute = w.minute_;
        i.length = w.length_;
        i.label = w.label_;
        if (!g_readable) { svc::sendReply(client, msg, no("The file with the alarms can't be read, so nothing is written to it.")); return; }
        r.id_ = g_clock.set(std::move(i), now);
        if (!r.id_) { svc::sendReply(client, msg, no(w.id_ ? "It isn't there any more." : "There are too many. Remove some first.")); return; }
        break;
    }
    case ClockOpcode::Remove:
    case ClockOpcode::Act: {
        ClockAct a{};
        std::memcpy(&a, msg.payload_, sizeof(a));
        bool ok = false;
        if (static_cast<ClockOpcode>(msg.opcode_) == ClockOpcode::Remove) ok = g_clock.remove(a.id_);
        else switch (a.action_) {
            case ClockAction::Start:  ok = g_clock.start(a.id_, now); break;
            case ClockAction::Pause:  ok = g_clock.pause(a.id_, now); break;
            case ClockAction::Reset:  ok = g_clock.reset(a.id_); break;
            case ClockAction::Snooze: ok = g_clock.snooze(a.id_, now); break;
            case ClockAction::Stop:   ok = g_clock.stop(a.id_); break;
        }
        if (!ok) { svc::sendReply(client, msg, no("It isn't there any more.")); return; }
        r.id_ = a.id_;
        break;
    }
    default: svc::sendReply(client, msg, no("That isn't known here.")); return;
    }
    r.ok_ = 1;
    svc::sendReply(client, msg, r);
    changed();
} catch (...) {}

}  // namespace fbx::xserver
