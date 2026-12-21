#pragma once

// Accounts (#37): what the five account actions of the root broker accept, and how
// the accounts are read. Pure: no files opened here, so all of it is unit-tested.
//
//   account.picture   "1": the caller's chosen picture (a file of theirs, a fixed name) becomes
//                     theirs on the sign-in and lock screens; "0": none again
//   account.name      the caller's own full name
//   account.password  "<current>\n<new>": the caller's own, once the current one is right
//   account.add       "<login>:<0|1 administrator>:<full name>\n<password>": an administrator only
//   account.remove    "<login>:<0 keep | 1 delete their files>": an administrator only; never
//                     themselves, never the last administrator who can sign in
//
// Who is a person: login_people.h's signsIn (uid 1000..65533, a real shell). An
// administrator: in the group wheel.

#include "xserver/login_people.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::accounts {

inline constexpr std::string_view kFacesDir   = "/var/db/freebsd-x/faces";      // one file per login
inline constexpr std::string_view kPictureIn  = ".config/freebsd-x/account-picture";   // in the caller's home
inline constexpr size_t           kPictureMax = 2u << 20;                       // 2 MiB

// A login name pw(8) and everything else take: a lower-case letter or '_' first, then
// lower-case letters, digits, '_' and '-'; 1..16. Never one of the system's own.
inline bool validLogin(std::string_view s) noexcept {
    if (s.empty() || s.size() > 16) return false;
    const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
    if (!lower(s[0]) && s[0] != '_') return false;
    for (char c : s)
        if (!lower(c) && !(c >= '0' && c <= '9') && c != '_' && c != '-') return false;
    for (std::string_view taken : {"root", "toor", "daemon", "operator", "bin", "tty", "kmem", "games", "news", "man",
                                   "sshd", "smmsp", "mailnull", "bind", "unbound", "proxy", "_pflogd", "_dhcp", "uucp",
                                   "pop", "auditdistd", "www", "ntpd", "_ypldap", "hast", "tests", "nobody", "wheel"})
        if (s == taken) return false;
    return true;
}

// A full name as it's kept (the GECOS field): 1..64 bytes, no control characters, and
// neither ':' (the field's end) nor ',' (GECOS's own parts). UTF-8 is let through.
inline bool validFullName(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64 || s.front() == ' ' || s.back() == ' ') return false;
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f || c == ':' || c == ',') return false;
    return true;
}

// A password: 1..256 bytes, no control characters (a line end is where it ends for pw -h 0).
inline bool validPassword(std::string_view s) noexcept {
    if (s.empty() || s.size() > 256) return false;
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f) return false;
    return true;
}

struct PasswordChange { std::string_view current, next; };
inline std::optional<PasswordChange> parsePasswordChange(std::string_view arg) noexcept {
    const auto nl = arg.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;
    PasswordChange c{arg.substr(0, nl), arg.substr(nl + 1)};
    if (!validPassword(c.current) || !validPassword(c.next)) return std::nullopt;
    return c;
}

struct NewPerson { std::string_view login; bool admin; std::string_view full_name, password; };
inline std::optional<NewPerson> parseAdd(std::string_view arg) noexcept {
    const auto nl = arg.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;
    const std::string_view head = arg.substr(0, nl);
    const auto c1 = head.find(':');
    if (c1 == std::string_view::npos || c1 + 2 >= head.size() || head[c1 + 2] != ':') return std::nullopt;
    const char a = head[c1 + 1];
    if (a != '0' && a != '1') return std::nullopt;
    NewPerson p{head.substr(0, c1), a == '1', head.substr(c1 + 3), arg.substr(nl + 1)};
    if (!validLogin(p.login) || !validFullName(p.full_name) || !validPassword(p.password)) return std::nullopt;
    return p;
}

struct Removal { std::string_view login; bool delete_files; };
inline std::optional<Removal> parseRemove(std::string_view arg) noexcept {
    if (arg.size() < 3 || arg[arg.size() - 2] != ':') return std::nullopt;
    const char d = arg.back();
    if (d != '0' && d != '1') return std::nullopt;
    Removal r{arg.substr(0, arg.size() - 2), d == '1'};
    if (!validLogin(r.login)) return std::nullopt;
    return r;
}

// What the broker will take for each (validateOp's part).
inline bool validPictureArg(std::string_view a) noexcept { return a == "0" || a == "1"; }

// A picture file's first bytes: PNG or JPEG, and nothing else is kept.
inline bool pictureKind(const uint8_t* b, size_t n) noexcept {
    static constexpr uint8_t kPng[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (n >= sizeof(kPng) && std::equal(std::begin(kPng), std::end(kPng), b)) return true;
    return n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff;
}

// ── Reading the accounts: /etc/passwd and /etc/group (or a made-up folder's, in tests) ──

struct Person {
    std::string login, full_name, home, shell;
    uint32_t uid = 0, gid = 0;
};

inline std::vector<std::string_view> fields(std::string_view line, char sep) {
    std::vector<std::string_view> f;
    size_t at = 0;
    for (;;) {
        const auto e = line.find(sep, at);
        f.push_back(line.substr(at, e == std::string_view::npos ? std::string_view::npos : e - at));
        if (e == std::string_view::npos) return f;
        at = e + 1;
    }
}

inline std::optional<uint32_t> number(std::string_view s) noexcept {
    if (s.empty() || s.size() > 9) return std::nullopt;
    uint32_t v = 0;
    for (char c : s) { if (c < '0' || c > '9') return std::nullopt; v = v * 10 + static_cast<uint32_t>(c - '0'); }
    return v;
}

// Everyone in a passwd file (people and the system's own); full_name is GECOS's first part.
inline std::vector<Person> readPasswd(std::string_view text) {
    std::vector<Person> out;
    size_t at = 0;
    while (at < text.size()) {
        auto e = text.find('\n', at);
        if (e == std::string_view::npos) e = text.size();
        const std::string_view line = text.substr(at, e - at);
        at = e + 1;
        if (line.empty() || line[0] == '#') continue;
        const auto f = fields(line, ':');
        if (f.size() != 7) continue;
        const auto uid = number(f[2]), gid = number(f[3]);
        if (!uid || !gid) continue;
        Person p;
        p.login = std::string(f[0]);
        p.uid = *uid; p.gid = *gid;
        p.full_name = std::string(f[4].substr(0, f[4].find(',')));
        p.home = std::string(f[5]);
        p.shell = std::string(f[6]);
        out.push_back(std::move(p));
    }
    return out;
}

inline bool isPerson(const Person& p) {
    return signsIn(std::to_string(p.uid), p.shell);
}

// Who is in the group wheel (its own members; gid 0 as a primary group, too).
inline std::vector<std::string> admins(std::string_view group_text, const std::vector<Person>& people) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < group_text.size()) {
        auto e = group_text.find('\n', at);
        if (e == std::string_view::npos) e = group_text.size();
        const auto f = fields(group_text.substr(at, e - at), ':');
        at = e + 1;
        if (f.size() == 4 && f[0] == "wheel" && !f[3].empty())
            for (auto m : fields(f[3], ',')) if (!m.empty()) out.emplace_back(m);
    }
    for (const auto& p : people)
        if (p.gid == 0 && std::find(out.begin(), out.end(), p.login) == out.end()) out.push_back(p.login);
    return out;
}

inline const Person* byLogin(const std::vector<Person>& all, std::string_view login) {
    for (const auto& p : all) if (p.login == login) return &p;
    return nullptr;
}
inline const Person* byUid(const std::vector<Person>& all, uint32_t uid) {
    for (const auto& p : all) if (p.uid == uid) return &p;
    return nullptr;
}

inline bool isAdmin(std::string_view login, const std::vector<std::string>& admins_now) {
    return std::find(admins_now.begin(), admins_now.end(), login) != admins_now.end();
}

// Why a removal is refused, or nothing: it's allowed.
enum class Refusal { None, NotAdmin, Self, NoSuchPerson, LastAdmin };
inline Refusal mayRemove(const Person& caller, std::string_view target, const std::vector<Person>& all,
                         const std::vector<std::string>& admins_now) {
    if (!isAdmin(caller.login, admins_now)) return Refusal::NotAdmin;
    if (target == caller.login) return Refusal::Self;
    const Person* t = byLogin(all, target);
    if (!t || !isPerson(*t)) return Refusal::NoSuchPerson;
    if (isAdmin(t->login, admins_now)) {
        int others = 0;   // administrators who can still sign in, without them
        for (const auto& a : admins_now)
            if (a != t->login) if (const Person* p = byLogin(all, a); p && isPerson(*p)) ++others;
        if (others == 0) return Refusal::LastAdmin;
    }
    return Refusal::None;
}

// pw(8)'s command lines. `etc` set: a made-up accounts folder (tests: pw -V); `homes`
// where new homes go then.
struct Where { std::string etc, homes; };
inline std::vector<std::string> pwBase(const Where& w) {
    std::vector<std::string> a{"pw"};
    if (!w.etc.empty()) { a.push_back("-V"); a.push_back(w.etc); }
    return a;
}
inline std::vector<std::string> addArgv(const Where& w, const NewPerson& p) {
    auto a = pwBase(w);
    for (std::string_view s : {"useradd", "-n"}) a.emplace_back(s);
    a.emplace_back(p.login);
    a.emplace_back("-m");
    a.emplace_back("-M"); a.emplace_back("0700");   // their files are theirs alone (pw's default is 0755)
    a.emplace_back("-c");
    a.emplace_back(p.full_name);
    a.emplace_back("-s");
    a.emplace_back("sh");                           // (pw finds it in /bin)
    if (!w.homes.empty()) { a.emplace_back("-b"); a.push_back(w.homes); }
    // video: the GPU's nodes are root:video 0660, and each person's desktop runs as
    // them (xsessiond_desktop); wheel: an administrator.
    a.emplace_back("-G");
    a.emplace_back(p.admin ? "wheel,video" : "video");
    a.emplace_back("-h"); a.emplace_back("0");      // the password, on its standard input
    return a;
}
inline std::vector<std::string> removeArgv(const Where& w, std::string_view login, bool delete_files) {
    auto a = pwBase(w);
    for (std::string_view s : {"userdel", "-n"}) a.emplace_back(s);
    a.emplace_back(login);
    if (delete_files) a.emplace_back("-r");
    return a;
}
inline std::vector<std::string> nameArgv(const Where& w, std::string_view login, std::string_view full_name) {
    auto a = pwBase(w);
    for (std::string_view s : {"usermod", "-n"}) a.emplace_back(s);
    a.emplace_back(login);
    a.emplace_back("-c");
    a.emplace_back(full_name);
    return a;
}
inline std::vector<std::string> passwordArgv(const Where& w, std::string_view login) {
    auto a = pwBase(w);
    for (std::string_view s : {"usermod", "-n"}) a.emplace_back(s);
    a.emplace_back(login);
    a.emplace_back("-h"); a.emplace_back("0");
    return a;
}

}  // namespace fbx::xserver::accounts
