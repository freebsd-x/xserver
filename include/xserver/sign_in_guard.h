#pragma once
// Who may try a password, and when: for what takes sign-ins from the network (Remote
// Desktop). Wrong tries from an address lock that address out for a while, longer each
// time; and only so many may be signing in at once, so a crowd can't hold every place
// or try many passwords side by side. Nothing here knows of sockets or clocks: the
// caller says who and when, so it can be tested with made-up times.

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>

namespace fbx::xserver {

class SignInGuard {
public:
    struct Limits {
        int tries = 5;                      // wrong ones in a row from an address before it's locked out
        int64_t first_lock_ms = 60'000;     // the first lock; each further one is twice as long ...
        int64_t longest_lock_ms = 3'600'000;    // ... up to this
        int64_t forget_ms = 3'600'000;      // an address that has been quiet this long starts afresh
        int at_once = 4;                    // signing in at the same time, in all
        int at_once_each = 2;               // ... and from one address
        size_t addresses = 4096;            // how many are remembered (the quietest go first)
    };

    SignInGuard() = default;
    explicit SignInGuard(Limits l) : l_(l) {}

    // A connection from `who` wants to sign in. False: not now (it's locked out, or too many are at it).
    // True: it may, and done() must be told how it went.
    [[nodiscard]] bool begin(const std::string& who, int64_t now_ms) {
        forget(now_ms);
        // (No room to remember another: it isn't heard, rather than heard uncounted.)
        if (seen_.size() >= l_.addresses && !seen_.count(who)) return false;
        Seen& s = seen_[who];
        s.last_ms = now_ms;
        if (now_ms < s.locked_until_ms || trying_ >= l_.at_once || s.trying >= l_.at_once_each) return false;
        ++trying_;
        ++s.trying;
        return true;
    }
    // How a sign-in that begin() allowed ended. `right`: the password was. A connection that
    // went away before giving one counts as neither.
    enum How { Right, Wrong, Gone };
    void done(const std::string& who, How how, int64_t now_ms) {
        trying_ = std::max(0, trying_ - 1);
        const auto it = seen_.find(who);
        if (it == seen_.end()) return;
        Seen& s = it->second;
        s.trying = std::max(0, s.trying - 1);
        s.last_ms = now_ms;
        if (how == Right) { s.wrong = 0; s.locks = 0; s.locked_until_ms = 0; }
        else if (how == Wrong && ++s.wrong >= l_.tries) {
            s.wrong = 0;
            int64_t lock = l_.first_lock_ms;
            for (int i = 0; i < s.locks && lock < l_.longest_lock_ms; ++i) lock *= 2;
            s.locked_until_ms = now_ms + std::min(lock, l_.longest_lock_ms);
            ++s.locks;
        }
    }
    // How long `who` is still locked out (0: it isn't).
    [[nodiscard]] int64_t lockedFor(const std::string& who, int64_t now_ms) const {
        const auto it = seen_.find(who);
        return it == seen_.end() ? 0 : std::max<int64_t>(0, it->second.locked_until_ms - now_ms);
    }

private:
    struct Seen {
        int wrong = 0, locks = 0, trying = 0;
        int64_t locked_until_ms = 0, last_ms = 0;
    };
    Limits l_;
    std::map<std::string, Seen> seen_;
    int trying_ = 0;

    void forget(int64_t now_ms) {
        std::erase_if(seen_, [&](const auto& s) { return s.second.trying == 0 && now_ms >= s.second.locked_until_ms && now_ms - s.second.last_ms >= l_.forget_ms; });
        // (Still too many: a flood of addresses. Those not locked and not signing in go, the quietest first.)
        while (seen_.size() >= l_.addresses) {
            auto oldest = seen_.end();
            for (auto it = seen_.begin(); it != seen_.end(); ++it)
                if (it->second.trying == 0 && now_ms >= it->second.locked_until_ms && (oldest == seen_.end() || it->second.last_ms < oldest->second.last_ms)) oldest = it;
            if (oldest == seen_.end()) break;
            seen_.erase(oldest);
        }
    }
};

}  // namespace fbx::xserver
