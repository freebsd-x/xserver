// SPDX-License-Identifier: MIT
// Signing in with a PIN (roadmap "Signing in with a PIN", step 1): a short code of digits that
// unlocks this one computer in place of the account's password. For this computer alone: never
// sent anywhere, never taken over the network or by Remote Desktop, never for an administrator's
// action. xsessiond (root) keeps and checks it; nothing else reads the file.
//
// What's kept: one line per person, "login:digits:hash", the hash crypt(3)'s salted SHA-512 with
// many rounds, in a file only root reads (kPinsFile). How many digits is kept too, so the lock
// screen can try the PIN once they're all typed, with no Enter (as Windows does; it tells no more
// than the dots on the screen do). A short PIN can still be guessed by someone who
// can read the disk, however slow the hash: Settings says so. It's a convenience on a computer
// already at home, not a protection of its own.
//
// When the password is asked for instead (the user's choice, 2026-12-29): after a restart (the
// gate lives in xsessiond's memory, so a new start knows no password yet), after 5 wrong PINs
// (each wrong one after the first makes the next wait longer), and after 7 days without the
// password.
#pragma once

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace fbx::xserver::pin {

inline constexpr const char* kPinsFile = "/var/db/freebsdx/pins";   // root's, 0600
inline constexpr size_t kShortest = 4, kLongest = 12;               // 6 suggested
inline constexpr unsigned kRounds = 100000;    // ~0.14 s on the ZenBook (crypt(3), 2026-12-31)
inline constexpr unsigned kMostWrong = 5;
inline constexpr time_t kPasswordEvery = 7 * 24 * 3600;

// Digits only, 4 to 12 of them.
inline bool valid(std::string_view p) {
    if (p.size() < kShortest || p.size() > kLongest) return false;
    for (char c : p)
        if (c < '0' || c > '9') return false;
    return true;
}

// The salt crypt(3) is given: "$6$rounds=N$" and 16 characters of its alphabet, at random.
inline std::string newSetting() {
    static const char abc[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    std::string s = "$6$rounds=" + std::to_string(kRounds) + "$";
    for (int i = 0; i < 16; ++i) s += abc[arc4random_uniform(sizeof abc - 1)];
    return s + "$";
}

// The hash to keep, or "" (crypt(3) refused). The PIN must be valid().
inline std::string hash(std::string_view p, const std::string& setting = newSetting()) {
    if (!valid(p)) return {};
    const std::string pin(p);
    const char* h = ::crypt(pin.c_str(), setting.c_str());
    if (!h || std::strncmp(h, "$6$", 3) != 0) return {};
    return h;
}

// Is it this hash's PIN? (A short one's right or wrong in the same time: crypt(3) does the work.)
inline bool matches(std::string_view p, const std::string& kept) {
    if (!valid(p) || kept.compare(0, 3, "$6$") != 0) return false;
    const std::string pin(p);
    const char* h = ::crypt(pin.c_str(), kept.c_str());
    if (!h || std::strlen(h) != kept.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < kept.size(); ++i) diff |= static_cast<unsigned char>(h[i] ^ kept[i]);
    return diff == 0;
}

// What a login has in the file.
struct Kept {
    unsigned digits = 0;
    std::string hash;
};

// "digits:hash", what's after the login (with() takes it).
inline std::string entry(std::string_view pin, std::string_view h) {
    return std::to_string(pin.size()) + ":" + std::string(h);
}

// The file: "login:digits:hash" lines. A login's, if it has one (and it reads right).
inline std::optional<Kept> of(std::string_view text, std::string_view login) {
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || line.substr(0, colon) != login) continue;
        const std::string_view rest = line.substr(colon + 1);
        const size_t c2 = rest.find(':');
        if (c2 == 0 || c2 > 2 || c2 == std::string_view::npos || c2 + 1 >= rest.size()) return std::nullopt;
        unsigned n = 0;
        for (char c : rest.substr(0, c2)) {
            if (c < '0' || c > '9') return std::nullopt;
            n = n * 10 + static_cast<unsigned>(c - '0');
        }
        if (n < kShortest || n > kLongest) return std::nullopt;
        return Kept{n, std::string(rest.substr(c2 + 1))};
    }
    return std::nullopt;
}

// The file with that login's line put in, changed, or (entry "") taken out; other lines as they
// were.
inline std::string with(std::string_view text, std::string_view login, std::string_view h) {
    std::string out;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        const size_t colon = line.find(':');
        if (line.empty() || (colon != std::string_view::npos && line.substr(0, colon) == login)) continue;
        out.append(line).push_back('\n');
    }
    if (!h.empty()) out.append(login).append(":").append(h).push_back('\n');
    return out;
}

// A login fit for the file (no ':' or line break to make another line of it).
inline bool fitLogin(std::string_view login) {
    return !login.empty() && login.size() <= 32 && login.find_first_of(":\n\r") == std::string_view::npos;
}

// Whether a PIN may be tried now, and if not, why.
enum class May : uint8_t {
    Yes = 0,
    NotSet,          // no PIN: the password, as ever
    AfterRestart,    // no password given since xsessiond started
    TooManyWrong,    // 5 wrong in a row: the password, then the PIN again
    AWeek,           // 7 days since the password was last given
    Wait,            // a wrong one was just given: wait `wait_s`
};

struct Verdict {
    May may = May::Yes;
    unsigned wait_s = 0;
};

// One person's state, in xsessiond's memory alone (so a restart forgets it, as it should).
// Times are the wall clock's (time(3)): a week asleep is a week.
class Gate {
public:
    // The password was right (signing in, unlocking, Settings): the PIN's good again.
    void passwordGiven(time_t now) { password_at_ = now; wrong_ = 0; next_try_ = 0; }

    Verdict ask(bool set, time_t now) const {
        if (!set) return {May::NotSet, 0};
        if (password_at_ == 0) return {May::AfterRestart, 0};
        if (wrong_ >= kMostWrong) return {May::TooManyWrong, 0};
        // (A clock set back past the password: as long as it isn't before it by more than a day.)
        if (now - password_at_ >= kPasswordEvery || password_at_ - now > 24 * 3600) return {May::AWeek, 0};
        if (now < next_try_) return {May::Wait, static_cast<unsigned>(next_try_ - now)};
        return {};
    }

    // After a try that ask() allowed. Wrong ones: 1 then 2, 4, 8 s before the next try; the
    // fifth ends the PIN till the password.
    void tried(bool right, time_t now) {
        if (right) { wrong_ = 0; next_try_ = 0; return; }
        ++wrong_;
        next_try_ = wrong_ >= kMostWrong ? 0 : now + (time_t{1} << (wrong_ - 1));
    }

    unsigned wrong() const { return wrong_; }

private:
    time_t password_at_ = 0;
    unsigned wrong_ = 0;
    time_t next_try_ = 0;
};

// Everyone's gates, by login.
class Gates {
public:
    Gate& of(const std::string& login) { return gates_[login]; }
    void forget(const std::string& login) { gates_.erase(login); }   // (the account removed)
private:
    std::map<std::string, Gate> gates_;
};

// xsessiond's answer to AuthenticatePin (Reply::AuthResult's result). 1: right. 0: wrong, and
// another may be tried at once. 100 + digits: asked with no PIN, and one of that many may be
// tried. Negative: not taken, or wrong and now not taken, -(May << 16 | wait_s).
inline constexpr int32_t kRight = 1, kWrong = 0, kMayTry = 100;
inline int32_t answer(Verdict v, unsigned digits = 0) {
    if (v.may == May::Yes) return kMayTry + static_cast<int32_t>(digits <= kLongest ? digits : 0);
    return -static_cast<int32_t>((static_cast<uint32_t>(v.may) << 16) | (v.wait_s < 0xffff ? v.wait_s : 0xffff));
}
// How many digits, from a "may be tried" answer (0: not that answer).
inline unsigned digitsOf(int32_t r) {
    return r >= kMayTry && r <= kMayTry + static_cast<int32_t>(kLongest) ? static_cast<unsigned>(r - kMayTry) : 0;
}
inline Verdict fromAnswer(int32_t r) {
    if (r >= 0) return {};
    const uint32_t u = static_cast<uint32_t>(-static_cast<int64_t>(r));
    const uint32_t m = u >> 16;
    return {m <= static_cast<uint32_t>(May::Wait) ? static_cast<May>(m) : May::NotSet, u & 0xffff};
}

// What the lock and sign-in screens say for each answer (English; xkit translates).
inline const char* why(May m) {
    switch (m) {
    case May::Yes:          return "";
    case May::NotSet:       return "";
    case May::AfterRestart: return "Your password is needed after a restart.";
    case May::TooManyWrong: return "Too many wrong PINs. Enter your password.";
    case May::AWeek:        return "Your password is needed once a week.";
    case May::Wait:         return "Wrong PIN. Try again in a moment.";
    }
    return "";
}

}  // namespace fbx::xserver::pin
