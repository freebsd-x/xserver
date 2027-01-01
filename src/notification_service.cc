#include "xserver/notification_service.h"
#include "xserver/launch_policy.h"
#include "shared/app_data.h"

#include "shared/logger.h"
#include "shared/personal_data.h"
#include "xserver/ipc_socket.h"
#include "xserver/notice_book.h"
#include "xserver/notif_services.h"
#include "xserver/peer_identity.h"
#include "xserver/safe_store.h"
#include "xserver/wire_string.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/xbus_reply.h"

#include <cstring>
#include <ctime>
#include <iterator>
#include <set>
#include <sys/mman.h>
#include <unistd.h>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage&);   // xbus_dispatcher.cc

using namespace shared;

bool (*NotificationService::isAssistant)(const IpcSocket&) = [](const IpcSocket& c) {
    return !c.isTrusted() && peer::isOneOf(c.fd(), {"assistant"});
};

namespace {

constexpr const char* kName = "com.freebsdx.Notification";
NoticeBook g_book;
bool       g_readable = true;       // not: what's on the disk isn't written over
size_t     g_quietly = 0;           // how many came during this quiet time

std::string path() { return fbx::shared::appdata::desktop("notifications"); }

void tell(NotificationOpcode op, const void* payload = nullptr, size_t size = 0) {
    XBusMessage m{};
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    if (payload) std::memcpy(m.payload_, payload, size);
    (void)SendToShell(m);
}

void changed() {
    if (g_readable) safestore::write(path(), g_book.text(true));
    tell(NotificationOpcode::Changed);
}

void show(const Notice& n, uint32_t timeout) {
    NotificationPayload p{};
    p.id_ = n.id;
    personal::put(p.title_, n.title);
    personal::put(p.message_, n.message);
    personal::put(p.app_name_, n.app);
    const bool quiet = NotifScheduleService::holdNow(n.app);
    p.timeout_ms_ = quiet ? kNotificationNoCard : timeout == kNotificationNoCard ? 0 : timeout;
    if (quiet) ++g_quietly;
    // (Not what it says: the log isn't the place for who wrote to the user.)
    LOG_INFO("Notification {} from {}{}", n.id, n.app.empty() ? "a program" : n.app, quiet ? " (quiet time)" : "");
    tell(NotificationOpcode::Post, &p, sizeof(p));
    if (!quiet) NotifSoundService::playFor(n.app);
}

uint32_t take(const NotificationPayload& p, std::string opens, std::string what) {
    Notice n;
    n.title = wireString(p.title_);
    n.message = wireString(p.message_);
    n.app = wireString(p.app_name_);
    n.opens = std::move(opens);
    n.what = std::move(what);
    n.when = std::time(nullptr);
    if (!n.app.empty() && g_book.muted.contains(n.app)) {
        LOG_INFO("Notification from {}: it's muted", n.app);
        return 0;
    }
    NotifSoundService::noteApp(n.app);
    const Notice copy = n;
    const uint32_t id = g_book.add(std::move(n));
    changed();
    Notice now = copy;
    now.id = id;
    show(now, p.timeout_ms_);
    return id;
}

NotifMutedAppList mutedList() {
    NotifMutedAppList list{};
    for (const auto& name : g_book.muted) {
        if (list.count_ >= std::size(list.names_)) break;
        personal::put(list.names_[list.count_++], name);
    }
    return list;
}

// The program that sent it, if it's one the desktop can start again: what clicking opens.
std::string programOf(const std::shared_ptr<IpcSocket>& client) {
    const std::string exe = peer::executable(client->fd());
    const auto slash = exe.rfind('/');
    if (slash == std::string::npos) return {};
    return peer::isBuiltin(exe, exe.substr(slash + 1)) || exe.find(".xapp/") != std::string::npos ? exe : std::string();
}

}  // namespace

void NotificationService::init() noexcept try {
    const auto text = safestore::load(path(), "", {});
    g_readable = text.has_value();
    if (text) g_book.read(*text);
    else LOG_ERROR("Notifications: {} can't be read; it stays as it is", path());
} catch (...) { g_readable = false; }

uint32_t NotificationService::post(NotificationPayload payload, const std::string& opens, const std::string& what) noexcept try {
    return take(payload, opens, what);
} catch (...) { return 0; }

void NotificationService::sayTold() noexcept try {
    std::vector<svc::Told> now;
    {
        std::lock_guard lk(svc::g_told_mu);
        now.swap(svc::g_told);
    }
    for (const auto& t : now) {
        NotificationPayload p{};
        p.timeout_ms_ = t.timeout_ms;
        personal::put(p.app_name_, t.app);
        personal::put(p.title_, t.title.said());
        personal::put(p.message_, t.why.said());
        if (t.kept) post(p, t.opens, t.what);
        else {
            tell(NotificationOpcode::Post, &p, sizeof(p));      // (a card and no more)
            if (!NotifScheduleService::holdNow(t.app)) NotifSoundService::playFor(t.app);
        }
    }
} catch (...) {}

void NotificationService::tick() noexcept try {
    const auto back = g_book.due(std::time(nullptr));
    if (!back.empty()) changed();
    for (const Notice& n : back) show(n, 0);

    if (g_quietly && !NotifScheduleService::holdNow("")) {
        // Not one by one: they're in the list.
        NotificationPayload p{};
        personal::put(p.title_, xkit::trf(g_quietly == 1 ? "{0} notification while it was quiet" : "{0} notifications while it was quiet", {std::to_string(g_quietly)}));
        personal::put(p.message_, xkit::tr("They're in the list."));
        g_quietly = 0;
        tell(NotificationOpcode::Post, &p, sizeof(p));      // (id 0: a card and no more)
        NotifSoundService::playFor("");
    }
} catch (...) {}

bool NotificationService::ProcessMessage(std::shared_ptr<IpcSocket> client, const XBusMessage& msg) noexcept try {
    if (!client || std::strcmp(msg.service_name_, kName) != 0) return false;
    using Op = NotificationOpcode;
    const auto op = static_cast<Op>(msg.opcode_);
    const bool desktop = client->isTrusted();
    const bool settings = peer::isOneOf(client->fd(), {"settings"});     // (who is muted, and no more)
    const NoticeAsker who = desktop ? NoticeAsker::Desktop
                          : settings ? NoticeAsker::Settings
                          : isAssistant(*client) ? NoticeAsker::Assistant
                                                 : NoticeAsker::Other;
    // Its own: sent by this very program.
    const auto own = [&](uint32_t id) {
        const Notice* n = g_book.find(id);
        return n && (desktop || (!n->opens.empty() && n->opens == programOf(client)));
    };
    uint32_t done = 0;

    switch (op) {
    case Op::Post: {
        NotificationPayload p{};
        std::memcpy(&p, msg.payload_, sizeof(p));
        done = take(p, desktop ? std::string() : programOf(client), "");
        break;                                              // (its id, so that it can be taken back)
    }
    case Op::SetOpens: {
        NotificationOpens o{};
        std::memcpy(&o, msg.payload_, sizeof(o));
        if (!own(o.id_)) break;
        Notice* n = g_book.find(o.id_);
        if (desktop) n->opens = wireString(o.app_);
        const std::string what = wireString(o.what_);
        if (!desktop && !launch_policy::opensItself(what)) break;      // (clicked, it would start with that file)
        n->what = what;
        changed();
        done = 1;
        break;
    }
    case Op::Dismiss: {
        uint32_t id = 0;
        std::memcpy(&id, msg.payload_, sizeof(id));
        if (!own(id) || !g_book.clear(id)) break;
        changed();
        tell(Op::Dismiss, &id, sizeof(id));
        done = 1;
        break;
    }
    case Op::GetMutedApps:
        svc::sendReply(client, msg, mutedList());
        return true;
    case Op::Senders: {
        if (!noticeMay(who, op)) break;
        std::set<std::string> names(g_book.muted);
        for (const Notice& n : g_book.all()) if (!n.app.empty()) names.insert(n.app);
        NotificationSender s{};
        std::memcpy(&s.index_, msg.payload_, sizeof(s.index_));
        s.total_ = static_cast<uint32_t>(names.size());
        if (s.index_ < names.size()) {
            const std::string& name = *std::next(names.begin(), s.index_);
            personal::put(s.app_name_, name);
            s.muted_ = g_book.muted.contains(name) ? 1u : 0u;
        }
        svc::sendReply(client, msg, s);
        return true;
    }
    case Op::ListAll: case Op::Clear: case Op::Snooze: case Op::Seen: case Op::MuteApp: case Op::UnmuteApp:
    {
        NotificationClear wants{};
        std::memcpy(&wants, msg.payload_, sizeof(wants));
        if (!noticeMay(who, op, &wants)) { LOG_WARN("Notifications: operation {} isn't this program's to do", msg.opcode_); break; }
    }
        if (op == Op::ListAll) {
            const std::string all = g_book.text(false);
            const UniqueFd fd(::memfd_create("notifications", MFD_CLOEXEC));
            NotificationCount c{};
            if (fd.isValid() && ::pwrite(fd.get(), all.data(), all.size(), 0) == static_cast<ssize_t>(all.size())) {
                c.count_ = static_cast<uint32_t>(std::ranges::count_if(g_book.all(), [](const Notice& n) { return !n.until; }));
                c.unseen_ = static_cast<uint32_t>(g_book.unseen());
            }
            svc::sendReply(client, msg, c, fd.get());
            return true;
        }
        if (op == Op::Clear) {
            NotificationClear c{};
            std::memcpy(&c, msg.payload_, sizeof(c));
            done = c.id_ ? g_book.clear(c.id_) : g_book.clearOf(wireString(c.app_));
        } else if (op == Op::Snooze) {
            NotificationSnooze s{};
            std::memcpy(&s, msg.payload_, sizeof(s));
            done = g_book.snooze(s.id_, std::time(nullptr) + 60 * static_cast<int64_t>(std::clamp(s.minutes_, 1u, 7u * 24 * 60)));
        } else if (op == Op::Seen) {
            done = g_book.see();
        } else {
            NotifAppMuteRequest r{};
            std::memcpy(&r, msg.payload_, sizeof(r));
            const std::string app = personal::cut(wireString(r.app_name_), 43);
            if (!app.empty()) done = op == Op::MuteApp ? g_book.muted.insert(app).second : g_book.muted.erase(app) > 0;
            if (done) {
                const auto list = mutedList();
                tell(Op::MutedAppsChanged, &list, sizeof(list));
                // And whoever shows the list (Settings, open while the shell mutes one) asks
                // anew: told that it changed, not what is in it.
                svc::broadcast<char>(kName, static_cast<uint32_t>(Op::MutedAppsChanged), nullptr);
            }
        }
        if (done) changed();
        break;
    default: return false;
    }
    svc::sendReply(client, msg, done);
    return true;
} catch (...) { return true; }

}  // namespace fbx::xserver
