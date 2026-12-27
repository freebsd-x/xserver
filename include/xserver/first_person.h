#pragma once

// The first start of a computer that nobody uses (Recovery's "Remove everything" leaves one so):
// the sign-in screen asks who will, and the root service makes that person, an administrator,
// this once. Pure: what's taken, who may ask for it, and the commands it comes to.
//
// A person can be made here with no password asked, so all of these must hold: the mark that
// Recovery left (recovery_erase.h) is there and root's, nobody on the computer can sign in, and
// it's the sign-in screen that asks. A power cut after the account is made leaves the mark, which then
// means nothing: there is somebody.

#include "xserver/account_ops.h"
#include "xserver/install_plan.h"
#include "xserver/recovery_erase.h"

namespace fbx::xserver::firstperson {

inline bool nobodyYet(bool marked, const std::vector<accounts::Person>& all) {
    return marked && std::ranges::none_of(all, [](const auto& p) { return accounts::isPerson(p); });
}
inline bool mayAsk(bool marked, const std::vector<accounts::Person>& all, std::optional<uint32_t> sign_in_screen, uint32_t caller) {
    return nobodyYet(marked, all) && sign_in_screen && *sign_in_screen == caller && caller != 0;
}

// "name=value" lines, as the installer's app says them; nothing if one is missing, odd or said twice.
struct Answers { std::string login, full_name, password_hash, hostname, keyboard, locale, timezone; bool clock_local = false; };
inline std::optional<Answers> read(std::string_view text) {
    Answers a;
    std::string clock = "0";
    const std::pair<std::string_view, std::string*> to[] = {{"login", &a.login}, {"full_name", &a.full_name}, {"password_hash", &a.password_hash},
        {"hostname", &a.hostname}, {"keyboard", &a.keyboard}, {"locale", &a.locale}, {"timezone", &a.timezone}, {"clock_local", &clock}};
    std::vector<std::string_view> seen;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view l = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (l.empty()) continue;
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos) return std::nullopt;
        const auto name = l.substr(0, eq);
        const auto t = std::ranges::find(to, name, &std::pair<std::string_view, std::string*>::first);
        if (t == std::end(to) || std::ranges::find(seen, name) != seen.end()) return std::nullopt;
        seen.push_back(name);
        *t->second = l.substr(eq + 1);
    }
    if (clock != "0" && clock != "1") return std::nullopt;
    a.clock_local = clock == "1";
    using namespace install;
    // (The account must be one that both the installer's rules and the desktop's take.)
    if (!goodLogin(a.login) || !accounts::validLogin(a.login) || !goodFullName(a.full_name) || !goodHash(a.password_hash) || !goodHostname(a.hostname) ||
        !goodTimezone(a.timezone) || a.keyboard.empty() || a.keyboard.size() > 32 || !plainWord(a.keyboard, "_-:") ||
        a.locale.empty() || a.locale.size() > 32 || !plainWord(a.locale, "_-.")) return std::nullopt;
    return a;
}

// The account last but the mark: what's before it can be done again, if the power goes.
inline std::vector<install::Step> steps(const Answers& a) {
    std::vector<install::Step> out;
    const std::string say = "Setting it up";
    const auto run = [&](std::vector<std::string> argv, bool may_fail = false, std::string input = {}) {
        install::Step s;
        s.say = say; s.argv = std::move(argv); s.may_fail = may_fail; s.input = std::move(input);
        out.push_back(std::move(s));
    };
    const auto write = [&](std::string path, std::string text) {
        install::Step s;
        s.kind = install::Step::Kind::Write;
        s.say = say; s.path = std::move(path); s.text = std::move(text);
        out.push_back(std::move(s));
    };
    run({"/usr/sbin/tzsetup", "-s", a.timezone});
    if (a.clock_local) write("/etc/wall_cmos_clock", "");
    else run({"/bin/rm", "-f", "/etc/wall_cmos_clock"});
    run({"/sbin/adjkerntz", "-a"}, true);
    run({"/usr/sbin/sysrc", "hostname=" + a.hostname});
    run({"/bin/hostname", a.hostname}, true);
    write("/usr/local/etc/freebsdx/first-start", "locale=" + a.locale + "\nkeyboard=" + a.keyboard + "\n");
    run({"/usr/sbin/pw", "useradd", "-n", a.login, "-c", a.full_name.empty() ? a.login : a.full_name, "-G", "wheel,video", "-m", "-M", "0700",
         "-s", "/bin/sh", "-H", "0"}, false, a.password_hash + "\n");
    run({"/bin/rm", "-f", std::string(recovery::kNewComputer)}, true);
    return out;
}

}  // namespace fbx::xserver::firstperson
