#pragma once
// Whose desktop the sign-in screen may open.
//
// xsessiond's sign-in screen hands over: it starts a desktop as the person who signed in.
// A desktop started by hand (session/startx) has a sign-in screen too, but every program of
// it runs as the account that started it, whoever's password is typed. So there only that
// account may sign in: another's right password would open this one's files and rights
// (2027-01-02: signed in as ahin, the desktop was wheel's).

#include <cerrno>
#include <cstdint>
#include <optional>
#include <pwd.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::owner {

// hands_over: the desktop is started elsewhere, as the one who signs in. who: the account's
// number, none if there is no such account. mine: the number this desktop runs as.
[[nodiscard]] inline bool mayOpen(bool hands_over, std::optional<uint32_t> who, uint32_t mine) noexcept {
    return hands_over || (who && *who == mine);
}

// The same for a line of the password file, whose number is still text.
[[nodiscard]] inline bool isOffered(bool hands_over, const std::string& uid, uint32_t mine) noexcept {
    return hands_over || uid == std::to_string(mine);
}

// An account's number by its name. (Not getpwnam: passwords are checked on a thread.)
[[nodiscard]] inline std::optional<uint32_t> numberOf(const char* login) {
    passwd is{}, *pw = nullptr;
    std::vector<char> room(4096);
    int e = 0;
    while ((e = ::getpwnam_r(login, &is, room.data(), room.size(), &pw)) == ERANGE && room.size() < (1u << 20)) room.resize(room.size() * 2);
    if (e != 0 || !pw) return std::nullopt;
    return static_cast<uint32_t>(pw->pw_uid);
}

}  // namespace fbx::xserver::owner
