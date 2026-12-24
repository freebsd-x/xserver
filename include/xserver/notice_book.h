#pragma once
// The notifications there are: kept until the user clears them, also over a restart
// (notification_service.cc puts them on the disk). Only the rules, so they can be tested.

#include "shared/personal_data.h"
#include "shared/protocol.h"
#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

struct Notice {
    uint32_t    id = 0;
    int64_t     when = 0;          // when it came (seconds since 1970)
    std::string title, message, app;
    std::string opens, what;       // the program or app it opens, and what in it
    int64_t     until = 0;         // put off till then
    bool        seen = false;
    bool operator==(const Notice&) const = default;
};

// Who may look at the list or change it. The list is the desktop's: who wrote to the
// user is nobody else's business. Settings may see who has sent any and mute them. The
// Assistant may read it ("what did I miss?") and clear one, or one app's (it asks the
// user first), never all of everyone's at once; it can't put any off, mark them seen
// or mute an app. Others: only their own (Post, Dismiss, SetOpens), as before.
enum class NoticeAsker { Other, Desktop, Settings, Assistant };

[[nodiscard]] inline bool noticeMay(NoticeAsker who, shared::NotificationOpcode op, const shared::NotificationClear* clear = nullptr) {
    using Op = shared::NotificationOpcode;
    if (who == NoticeAsker::Desktop) return true;
    switch (op) {
    case Op::Senders: return who == NoticeAsker::Settings;
    case Op::MuteApp: case Op::UnmuteApp: return who == NoticeAsker::Settings;
    case Op::ListAll: return who == NoticeAsker::Assistant;
    case Op::Clear:
        return who == NoticeAsker::Assistant && clear && (clear->id_ != 0 || clear->app_[0] != '\0');
    case Op::Snooze: case Op::Seen: return false;
    // Post, Dismiss, SetOpens, GetMutedApps: true here only because ProcessMessage still
    // checks what is the sender's own (own()) for them; this alone doesn't allow them.
    default: return true;
    }
}

class NoticeBook {
public:
    static constexpr size_t kMost = 200, kMostOfOne = 50;

    uint32_t add(Notice n) {
        // The same again (a program that keeps saying it): one, the newest.
        std::erase_if(all_, [&](const Notice& o) { return !o.until && o.app == n.app && o.title == n.title && o.message == n.message; });
        if (!n.id) n.id = next_;
        next_ = std::max(next_, n.id + 1);
        if (!next_) next_ = 1;
        const uint32_t id = n.id;
        const auto its = [&](const Notice& o) { return o.app == n.app; };
        if (static_cast<size_t>(std::ranges::count_if(all_, its)) >= kMostOfOne) all_.erase(std::ranges::find_if(all_, its));
        if (all_.size() >= kMost) all_.erase(all_.begin());
        all_.push_back(std::move(n));
        return id;
    }
    bool clear(uint32_t id) { return std::erase_if(all_, [id](const Notice& n) { return n.id == id; }) > 0; }
    // Of one app, or ("") all. Those put off stay: they were asked for.
    bool clearOf(std::string_view app) {
        return std::erase_if(all_, [&](const Notice& n) { return !n.until && (app.empty() || n.app == app); }) > 0;
    }
    bool snooze(uint32_t id, int64_t until) {
        Notice* n = find(id);
        if (n) n->until = until;
        return n != nullptr;
    }
    // Those whose time has come: they are new again.
    std::vector<Notice> due(int64_t now) {
        std::vector<Notice> back;
        for (size_t i = 0; i < all_.size();) {
            if (!all_[i].until || all_[i].until > now) { ++i; continue; }
            back.push_back(std::move(all_[i]));
            all_.erase(all_.begin() + static_cast<std::ptrdiff_t>(i));
        }
        for (Notice& n : back) {
            n.until = 0;
            n.when = now;
            n.seen = false;
            all_.push_back(n);
        }
        return back;
    }
    bool see() {
        bool any = false;
        for (Notice& n : all_) if (!n.until && !n.seen) any = n.seen = true;
        return any;
    }
    [[nodiscard]] Notice* find(uint32_t id) {
        const auto it = std::ranges::find_if(all_, [id](const Notice& n) { return n.id == id; });
        return it == all_.end() ? nullptr : &*it;
    }
    [[nodiscard]] size_t unseen() const { return static_cast<size_t>(std::ranges::count_if(all_, [](const Notice& n) { return !n.until && !n.seen; })); }
    [[nodiscard]] const std::vector<Notice>& all() const noexcept { return all_; }

    std::set<std::string> muted;

    // The list and the muted apps; with `whole`, for the disk, those put off as well.
    [[nodiscard]] std::string text(bool whole) const {
        std::vector<shared::personal::Fields> out;
        for (const Notice& n : all_) {
            if (n.until && !whole) continue;
            shared::personal::Fields f{{"id", std::to_string(n.id)}, {"when", std::to_string(n.when)}, {"title", n.title}, {"message", n.message}, {"app", n.app}};
            if (!n.opens.empty()) f.emplace_back("opens", n.opens);
            if (!n.what.empty()) f.emplace_back("what", n.what);
            if (n.until) f.emplace_back("until", std::to_string(n.until));
            if (n.seen) f.emplace_back("seen", "1");
            out.push_back(std::move(f));
        }
        for (const auto& m : muted) out.push_back({{"muted", m}});
        return shared::personal::writeRecords(out);
    }
    void read(std::string_view text) {
        for (const auto& f : shared::personal::readRecords(text)) {
            Notice n;
            for (const auto& [k, v] : f) {
                using shared::personal::cut, shared::personal::intOr;
                if (k == "muted") { if (!v.empty() && muted.size() < 200) muted.insert(cut(v, 43)); }
                else if (k == "id") n.id = static_cast<uint32_t>(intOr(v, 1, UINT32_MAX - 1, 0));
                else if (k == "when") n.when = intOr(v, 0, INT64_MAX, 0);
                else if (k == "title") n.title = cut(v, 47);
                else if (k == "message") n.message = cut(v, 155);
                else if (k == "app") n.app = cut(v, 43);
                else if (k == "opens") n.opens = cut(v, 1023);
                else if (k == "what") n.what = cut(v, 159);
                else if (k == "until") n.until = intOr(v, 0, INT64_MAX, 0);
                else if (k == "seen") n.seen = v == "1";
            }
            if (n.id && !find(n.id)) add(std::move(n));
        }
    }

private:
    std::vector<Notice> all_;
    uint32_t next_ = 1;
};

}  // namespace fbx::xserver
