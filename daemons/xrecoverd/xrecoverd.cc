// xrecoverd: Recovery's root helper. xsessiond starts it, on the recovery partition only.
//
//   xrecoverd look                finds the installed system, and who may manage it
//   xrecoverd disk    < password  the disk is encrypted: opened, until the computer restarts
//   xrecoverd unlock  < login\npassword    is that one of them? Then what else there is
//   xrecoverd run     < what=…    one action (recovery_plan.h), after an unlock that was right
//
// In /var/run: freebsdx-recovery (how it goes), .list (what was found: readRows()) and .open
// (there was a right unlock since the computer started). What was run: the log. No password is
// in any of them. SIGTERM stops a run. It refuses to do anything unless this system is Recovery
// (/etc/freebsdx-recovery): on an installed one its pool is the running system's.
//
// Tests (never root): FBX_RECOVERY_DRY, a folder with a master.passwd and a group in it. All
// is kept there, and no command is run; the disk's /home and the sticks are system/home and
// media there. A file "locked" there: an encrypted disk's password.
#include "xserver/home_copy.h"
#include "xserver/install_ops.h"
#include "xserver/recovery_erase.h"
#include "xserver/recovery_fill.h"
#include "xserver/recovery_plan.h"

#include <fstream>
#include <iterator>
#include <strings.h>
#include <sys/disk.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>

using namespace fbx::xserver;
using namespace fbx::xserver::recovery;
using install::Status;

namespace {

constexpr const char* kMark = "/etc/freebsdx-recovery";
constexpr const char* kPackages = "/usr/local/share/freebsdx-recovery/repos";

std::string g_dry;                                              // FBX_RECOVERY_DRY
std::string at(const char* name) { return (g_dry.empty() ? "/var/run" : g_dry) + "/freebsdx-recovery" + name; }

// Once the computer starts something else, it's done: a cancel after that changes nothing.
class Ops final : public install::RealOps {
public:
    using RealOps::RealOps;
    bool cancelled() override { return !settled_ && RealOps::cancelled(); }
    int run(const std::vector<std::string>& argv, const std::string& input, const std::function<void(std::string_view)>& line) override {
        const int rc = g_dry.empty() ? RealOps::run(argv, input, line) : dry(argv, input, line);
        if (rc == 0 && argv.size() == 5 && argv[3] == "activate") settled_ = true;
        return rc;
    }
    // What a command prints; what it's asked is in the log, what it says isn't.
    std::string say(const std::vector<std::string>& argv) {
        if (!g_dry.empty()) {
            const std::string e = kEnvs;
            if (std::ranges::find(argv, "filesystem,volume,snapshot") != argv.end()) {
                const std::string old = e + "/default\n" + e + "/default@2026-12-26\nzroot/home/ann\nzroot/photos\n", put = e + "/default@as-installed\n",
                                  ours = e + "/" + new_ + "\n" + e + "/" + new_ + "@as-installed\n";
                return "zroot\n" + e + "\nzroot/home\nzroot/usr\nzroot/var\nzroot/var/log\nzroot/tmp\n" + (new_.empty() ? old + put : erased_ ? ours : old + ours);
            }
            if (argv[0] == "/usr/sbin/zdb") {                   // (four pieces of 16 MB, 8 KB of them used)
                if (argv[1] == "-l")
                    return "LABEL 0\nstate: 1\nname: 'zroot'\nvdev_children: 1\ntype: 'disk'\nashift: 12\nasize: 67108864\nid: 0\nmetaslab_shift: 24\nlabels = 0 1 2 3\n";
                if (std::ranges::find(argv, "-b") != argv.end())
                    return "No leaks (block sum matches space maps exactly)\nbp allocated: 8192 avg: 4096\nbp deduped: 0\nbp cloned: 0\n";
                if (std::ranges::find(argv, "-mmmm") != argv.end()) return "Log Space Maps in Pool:\n";
                return "vdev 0 metaslab shift 24\nmetaslabs 4 offset spacemap free\nmetaslab 0 offset 0 spacemap 1 free 16M\nALLOC: 0 8192\n"
                       "metaslab 1 offset 1000000 spacemap 2 free 16M\nmetaslab 2 offset 2000000 spacemap 3 free 16M\nmetaslab 3 offset 3000000 spacemap 4 free 16M\n";
            }
            if (argv[1] == "status" && argv[2] == "-i")
                return ++looks_ < 4 ? "(" + std::to_string(looks_ * 25) + "% initialized, started at now)\n" : "(100% initialized, completed at now)\n";
            if (argv[1] == "get") return e + "/default\n";
            if (std::ranges::find(argv, "snapshot") != argv.end()) return e + "/default@2026-12-26\n" + e + "/default@as-installed\n";
            if (argv[1] == "list") return e + "\n" + e + "/default\n" + e + "/freebsdx-1.0.0.202612242210\n" + e + "/before-try\n";
            if (++looks_ < 4) return "scan: scrub in progress\n " + std::to_string(looks_ * 20) + ".5% done\nerrors: No known data errors\n";
            return "scan: scrub repaired 0B with 0 errors\nerrors: No known data errors\n";
        }
        std::string out;
        if (RealOps::run(argv, {}, [&](std::string_view l) { out.append(l).append("\n"); }) != 0) out.clear();
        return out;
    }

private:
    int dry(const std::vector<std::string>& argv, const std::string& input, const std::function<void(std::string_view)>& line) {
        const auto wait = [] { const timespec t{0, 60'000'000}; (void)::nanosleep(&t, nullptr); };
        if (argv.size() == 5 && argv[3] == "activate") new_ = argv[4];
        erased_ = erased_ || (argv[1] == "destroy" && !new_.empty());
        const bool big = std::ranges::find(argv, "install") != argv.end();
        std::ifstream lock(g_dry + "/locked");
        if (argv[0] == "/sbin/geli" || (lock && argv[1] == "import")) {
            const std::string password{std::istreambuf_iterator<char>(lock), {}};
            if (argv[1] != "attach") return (argv[1] == "dump") == !password.empty() ? 0 : 1;
            if (password.empty() || input != password + "\n") return 1;
            (void)::unlink((g_dry + "/locked").c_str());
        }
        for (int i = 1; big && i <= 40 && !cancelled(); ++i) { line("[" + std::to_string(i) + "/40] Extracting made-up-" + std::to_string(i)); wait(); }
        return 0;
    }
    bool settled_ = false;
    int looks_ = 0;
    std::string new_;                                           // (dry: the system made, and whether the rest went)
    bool erased_ = false;
};

bool all(const std::vector<Step>& steps, Ops& ops) {
    for (const auto& s : steps)
        if (ops.run(s.argv, s.input, [](std::string_view) {}) != 0 && !s.may_fail) return false;
    return true;
}
void closeAll(Ops& ops) { (void)all(recovery::close(), ops); }

std::string whole(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return {};
    std::string s = install::everythingFrom(fd);
    ::close(fd);
    return s;
}

// Which system starts: from the pool, brought in with nothing of it mounted.
std::string now(Ops& ops) {
    const auto o = recovery::open("default", false);            // (its first two: the folder, the pool)
    if (!all({o[0], o[1]}, ops)) return {};
    return bootEnv(ops.say({"/sbin/zpool", "get", "-H", "-o", "value", "bootfs", std::string(install::kPool)}));
}
// The system as it was put in: its snapshot, or "" (put in before there was one, or not by the installer).
std::string fresh(Ops& ops) { return asInstalled(ops.say({"/sbin/zfs", "list", "-H", "-t", "snapshot", "-o", "name", "-r", kEnvs})); }
// Its people. The pool is in, the system read-only at kSystem after this.
std::vector<Person> peopleOf(const std::string& env, Ops& ops) {
    const auto o = recovery::open(env, false);
    if (o.empty() || !all({o[2]}, ops)) return {};
    const std::string etc = g_dry.empty() ? std::string(kSystem) + "/etc" : g_dry;
    std::string passwd = whole(etc + "/master.passwd");
    auto p = people(passwd, whole(etc + "/group"));
    ::explicit_bzero(passwd.data(), passwd.size());
    return p;
}

// (A tab or a line end in a name would be another field.)
std::string plain(std::string s) { std::ranges::replace_if(s, [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' '); return s; }

// The desktop reads it: whole, or as it was.
bool found(const std::string& rows) {
    const std::string to = at(".list"), tmp = to + ".new";
    (void)::unlink(tmp.c_str());
    return install::writeWhole(tmp, rows, 0644, O_EXCL) && std::rename(tmp.c_str(), to.c_str()) == 0;
}

int look(Ops& ops) {
    const auto env = now(ops);
    const auto all = env.empty() ? std::vector<Person>{} : peopleOf(env, ops);
    closeAll(ops);
    std::string rows;
    if (env.empty() && ops.run(isEncrypted(), {}, [](std::string_view) {}) == 0) return found("locked\tdisk\n") ? 0 : 1;
    for (const auto& p : all)
        if (administrator(all, p.login)) rows += "admin\t" + p.login + "\t" + plain(p.full_name) + "\n";
    return !all.empty() && found(rows) ? 0 : 1;
}

int openTheDisk(Ops& ops) {
    std::string said = install::everythingFrom(STDIN_FILENO);
    const bool good = install::goodDiskPassword(said);
    Step s;
    if (good) s = openDisk(said);
    ::explicit_bzero(said.data(), said.size());
    const bool open = good && ops.run(s.argv, s.input, [](std::string_view) {}) == 0;
    ::explicit_bzero(s.input.data(), s.input.size());
    if (!open) ::sleep(2);                                      // (as below)
    return open ? 0 : 1;
}

int unlock(Ops& ops) {
    std::string said = install::everythingFrom(STDIN_FILENO);
    const auto key = readKey(said);
    if (!key) { ::explicit_bzero(said.data(), said.size()); return 1; }
    const std::string login(key->login);
    const auto env = now(ops);
    const auto all = env.empty() ? std::vector<Person>{} : peopleOf(env, ops);
    const Person* const p = administrator(all, login);
    // (Someone who isn't there takes as long as someone who is.)
    const char* const made = ::crypt(key->password.data(), p ? p->hash.c_str() : "$6$nobodynobody$");
    const bool right = p && made && p->hash.size() == std::strlen(made) &&
                       ::timingsafe_bcmp(made, p->hash.data(), p->hash.size()) == 0;
    ::explicit_bzero(said.data(), said.size());
    std::vector<std::string> there;
    const bool resets = right && !fresh(ops).empty();
    if (right) there = envs(ops.say({"/sbin/zfs", "list", "-H", "-o", "name", "-d", "1", "-S", "creation", kEnvs}));
    closeAll(ops);
    if (!right) { ::sleep(2); return 1; }                       // (not to be tried by the thousand)
    std::string rows;
    for (const auto& q : all) rows += "person\t" + q.login + "\t" + plain(q.full_name) + "\n";
    for (const auto& e : there) rows += (e == env ? "now\t" : "env\t") + e + "\n";
    if (resets) rows += "fresh\t" + std::string(install::kAsInstalled) + "\n";
    if (!found(rows)) return 2;
    (void)::unlink(at(".open").c_str());
    return install::writeWhole(at(".open"), "", 0600, O_EXCL) ? 0 : 2;
}

// The pool checks itself; this waits for it and says how far it is.
Status watch(Ops& ops, Status st) {
    for (;;) {
        const Scrub s = scrubbed(ops.say({"/sbin/zpool", "status", std::string(install::kPool)}));
        if (ops.cancelled()) { st.state = Status::State::Cancelled; return st; }
        if (s.over) { st.state = Status::State::Done; st.percent = 100; st.error = s.damage ? "damage" : ""; return st; }
        st.percent = s.percent;
        ops.publish(st);
        const timespec t{1, 0};
        (void)::nanosleep(&t, nullptr);
    }
}

// Somebody's files into a new folder on a stick that the desktop opened (disk.mount). It ends
// with "copied:<how many weren't>:<the folder>", or "room:<needed>:<free>" (bytes).
Status copyHome(Ops& ops, Status st, const Ask& ask) {
    const auto fail = [&](std::string why) { st.state = Status::State::Failed; st.error = std::move(why); ops.log("FAILED: " + st.error); return st; };
    std::string passwd = whole((g_dry.empty() ? std::string(kSystem) + "/etc" : g_dry) + "/master.passwd");
    const auto all = people(passwd, "");
    ::explicit_bzero(passwd.data(), passwd.size());
    const auto who = std::ranges::find(all, ask.login, &Person::login);
    const std::string name = who == all.end() ? "" : homeFolder(who->home);
    constexpr int kFolder = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    const int homes = ::open(((g_dry.empty() ? std::string(kSystem) : g_dry + "/system") + "/home").c_str(), kFolder);
    // The file systems of theirs, read-only, and closed again whatever happens.
    struct Opened {
        Ops& ops;
        std::vector<std::string> at;
        ~Opened() { while (!at.empty()) { (void)ops.run({"/sbin/umount", "-f", at.back()}, {}, [](std::string_view) {}); at.pop_back(); } }
    } opened{ops, {}};
    uint64_t shut = 0;
    const std::string set = std::string(install::kPool) + "/home";
    for (const auto& s : homeSystems(ops.say({"/sbin/zfs", "list", "-H", "-r", "-o", "name", set}), name)) {
        const std::string where = std::string(kSystem) + "/home/" + s;
        struct stat is{};
        if (::lstat(where.c_str(), &is) == 0 && S_ISDIR(is.st_mode) &&                 // (never through a link)
            ops.run({"/sbin/mount", "-t", "zfs", "-o", "ro", set + "/" + s, where}, {}, [](std::string_view) {}) == 0)
            opened.at.push_back(where);
        else if (s == name) return fail("That person's files can't be opened. They may be encrypted by themselves.");
        else { ++shut; ops.log("not copied: the file system " + s); }
    }
    const int from = homes < 0 || name.empty() ? -1 : ::openat(homes, name.c_str(), kFolder);
    if (from < 0) return fail("That person's files can't be found on the disk");
    // A file system of its own, opened there, or it would be this system's own disk that fills up.
    const std::string at = (g_dry.empty() ? "/media/" : g_dry + "/media/") + ask.to;
    const int stick = ::open(at.c_str(), kFolder);
    struct statfs fs{};
    if (stick < 0 || ::fstatfs(stick, &fs) != 0 || (g_dry.empty() && at != fs.f_mntonname)) return fail("The stick isn't there any more");
    if (fs.f_flags & MNT_RDONLY) return fail("That stick can't be written to");
    HomeCopy c;
    c.stopped = [&] { return ops.cancelled(); };
    c.log = [&](const std::string& l) { ops.log(l); };
    st.say = "Looking at the files";
    st.percent = 0;
    ops.publish(st);
    const uint64_t need = c.room(from), free = fs.f_bavail > 0 ? static_cast<uint64_t>(fs.f_bavail) * fs.f_bsize : 0;
    if (need == 0) return fail("There are no files in that person's folder");
    if (need > free) return fail("room:" + std::to_string(need) + ":" + std::to_string(free));
    st.say = "Copying the files";
    c.percent = [&](int p) { st.percent = p; ops.publish(st); };
    char when[32];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    std::strftime(when, sizeof(when), " %Y-%m-%d %H.%M.%S", ::localtime_r(&t, &tm));
    const std::string folder = "Files of " + ask.login + when;
    Copied r = c.copy(from, stick, folder, need);
    r.missed += shut;
    ops.log(std::to_string(r.files) + " files, " + std::to_string(r.bytes) + " bytes, " + std::to_string(r.missed) + " not copied: " + folder);
    (void)::fsync(stick);                                       // (the desktop closes the stick after this: that writes the rest)
    for (const int fd : {from, homes, stick}) ::close(fd);
    switch (r.end) {
    case Copied::End::Full:    return fail("The stick is full");
    case Copied::End::Gone:    return fail("The stick can't be written to any more");
    case Copied::End::Stopped: st.state = Status::State::Cancelled; return st;
    case Copied::End::Done:    break;
    }
    if (r.files == 0) return fail("None of the files could be copied");      // (never "copied" with nothing there)
    st.state = Status::State::Done;
    st.percent = 100;
    st.error = "copied:" + std::to_string(r.missed) + ":" + folder;
    return st;
}

// After blank(): the computer starts the new system whatever happens now, so every end says how
// much of the rest is gone. It ends with "left" when something couldn't be erased or written over.
std::string everything(Ops& ops) { return ops.say({"/sbin/zfs", "list", "-H", "-t", "filesystem,volume,snapshot", "-o", "name", "-r", std::string(install::kPool)}); }
// What the overwriting passed by (recovery_fill.h). The pool is closed.
bool fillPassedBy(Ops& ops, const std::function<void(int)>& percent) {
    const std::string pool(install::kPool), gpt = "/dev/gpt", plain = g_dry.empty() ? gpt + "/fbx-system" : g_dry + "/disk";
    const std::string part = ::access((plain + ".eli").c_str(), F_OK) == 0 ? plain + ".eli" : plain;
    uint64_t size = 0;
    if (const int fd = ::open(part.c_str(), g_dry.empty() ? O_RDONLY | O_CLOEXEC : O_RDWR | O_CREAT | O_CLOEXEC, 0600); fd >= 0) {
        if (!g_dry.empty()) (void)::ftruncate(fd, 80 << 20);
        const off_t end = ::lseek(fd, 0, SEEK_END);              // (a disk's too: devfs knows it)
        off_t media = 0;
        if (g_dry.empty() && ::ioctl(fd, DIOCGMEDIASIZE, &media) == 0) size = static_cast<uint64_t>(media);
        else if (end > 0) size = static_cast<uint64_t>(end);
        ::close(fd);
    }
    const std::string label = ops.say({"/usr/sbin/zdb", "-l", part}), check = ops.say({"/usr/sbin/zdb", "-e", "-p", gpt, "-b", pool}),
                      map = ops.say({"/usr/sbin/zdb", "-e", "-p", gpt, "-m", "--allocated-map", pool}),
                      log = ops.say({"/usr/sbin/zdb", "-e", "-p", gpt, "-mmmm", pool, "0", "0"});
    std::string why;
    const auto places = passedBy(label, check, map, log, size, pool, &why);
    uint64_t bytes = 0;
    for (const auto& p : places) bytes += p.size;
    ops.log(part + ", " + std::to_string(size) + " bytes: " + std::to_string(places.size()) + " places, " + std::to_string(bytes) + " bytes to write over");
    if (places.empty()) {                                       // (why, for whoever looks: numbers only)
        ops.log("what ZFS says of the closed pool doesn't agree; nothing was written: " + why);
        for (const std::string& text : {label, check, map}) ops.log(text.substr(0, 3000));
        const size_t changes = log.find("Log Space Maps in Pool:");
        ops.log(changes == std::string::npos ? "no log of changes" : log.substr(changes, 3000));
        return false;
    }
    return fill(part, places, percent);
}

Status eraseAll(Ops& ops, Status st, const std::string& env, bool quick) {
    bool whole = true;
    const auto doAll = [&](const std::vector<Step>& steps) {
        whole = whole && !steps.empty();
        for (const auto& s : steps) {
            if (st.say != s.say) { st.say = s.say; st.percent = -1; ops.publish(st); }
            ops.log("$ " + install::describe({s}));
            if (ops.run(s.argv, s.input, [&](std::string_view l) { ops.log("  " + std::string(l)); }) != 0 && !s.may_fail) { whole = false; ops.log("NOT DONE: " + s.argv[0] + " " + s.argv.back()); }
        }
    };
    // (Both are open since it was made. One that stays so isn't destroyed, and that's seen below.)
    for (const auto& at : {kNew, kSystem}) (void)ops.run({"/sbin/umount", "-f", std::string(at)}, {}, [](std::string_view) {});
    doAll(eraseRest(everything(ops), env));
    whole = erased(everything(ops), env) && whole;
    if (!quick) {
        doAll(dropLogs(everything(ops), env));
        doAll(overwrite());
        bool over = false;
        for (int idle = 0;;) {
            const Overwritten o = overwritten(ops.say({"/sbin/zpool", "status", "-i", std::string(install::kPool)}));
            if (o.over) { over = true; break; }
            if (!o.going && ++idle > 10) { whole = false; ops.log("NOT DONE: overwriting"); break; }
            if (o.going) { idle = 0; st.percent = o.percent; ops.publish(st); }
            const timespec t{1, 0};
            (void)::nanosleep(&t, nullptr);
        }
        if (over) {
            const bool so_far = whole;
            whole = true;
            doAll(shutPool());                                  // (still open: nothing is written)
            if (whole && !fillPassedBy(ops, [&](int p) { st.percent = p; ops.publish(st); })) { whole = false; ops.log("NOT DONE: what the overwriting passed by"); }
            doAll(openPool());
            const Scrub s = scrubbed(ops.say({"/sbin/zpool", "status", std::string(install::kPool)}));
            if (g_dry.empty() && (!s.over || s.damage)) { whole = false; ops.log("NOT DONE: the check of the disk found damage"); }
            whole = whole && so_far;
        }
    }
    doAll(forget(quick, whole));
    st.state = Status::State::Done;
    st.percent = 100;
    st.error = whole ? "" : "left";
    return st;
}

int run(Ops& ops) {
    std::string text = install::everythingFrom(STDIN_FILENO);
    const auto ask = readAsk(text);
    ::explicit_bzero(text.data(), text.size());
    Status st;
    st.say = "Looking at the system";
    ops.publish(st);
    const auto fail = [&](const char* why) {
        closeAll(ops);
        st.state = Status::State::Failed;
        st.error = why;
        ops.log(std::string("FAILED: ") + why);
        ops.publish(st);
        return 1;
    };
    struct stat open{};
    if (::lstat(at(".open").c_str(), &open) != 0 || !S_ISREG(open.st_mode) || open.st_uid != ::geteuid())
        return fail("An administrator's password comes first");
    if (!ask) return fail("That isn't something Recovery does");
    if (ask->what == Ask::What::Reinstall && g_dry.empty() && ::access(kPackages, F_OK) != 0)
        return fail("There is no place to download FreeBSD-X from yet");
    const auto env = now(ops);
    if (env.empty()) return fail("The system on the disk can't be read");
    char when[32];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    std::strftime(when, sizeof(when), ask->what == Ask::What::Reset || ask->what == Ask::What::Erase ? "reset.%Y%m%d%H%M" : "reinstalled.%Y%m%d%H%M", ::localtime_r(&t, &tm));
    const bool erase = ask->what == Ask::What::Erase, resets = erase || ask->what == Ask::What::Reset;
    const std::string snapshot = resets ? fresh(ops) : "";
    if (resets && snapshot.empty()) return fail("The system as it was installed isn't kept on this computer");
    // What this computer is called and its networks: read before, as each step is known before the first.
    std::string rc;
    if (ask->what == Ask::What::Reset) {
        if (g_dry.empty()) (void)ops.run(recovery::open(env, false).back().argv, {}, [](std::string_view) {});
        rc = whole((g_dry.empty() ? std::string(kSystem) + "/etc" : g_dry) + "/rc.conf");
        if (g_dry.empty()) (void)ops.run({"/sbin/umount", "-f", std::string(kSystem)}, {}, [](std::string_view) {});
        if (rc.empty()) ops.log("no rc.conf to read: the name and networks are as installed");
    }
    auto steps = stepsFor(*ask, env, when, kPackages, snapshot, rc);
    if (erase) {
        if (!canErase(everything(ops))) return fail("There is something on the disk that Recovery doesn't know. Nothing was erased.");
        steps = recovery::open(env, false);
        const auto more = blank(when, snapshot);
        steps.insert(steps.end(), more.begin(), more.end());
    }
    if (steps.empty()) return fail("That isn't something Recovery does");
    steps.erase(steps.begin(), steps.begin() + 2);              // (the pool is in already)
    std::vector<std::vector<std::string>> back;
    for (const auto& s : undo(*ask, env, when)) back.push_back(s.argv);
    // The end is said once the disk is let go of: the computer may be restarted then.
    class Held final : public install::RunOps {
    public:
        explicit Held(Ops& o) : o_(o) {}
        int run(const std::vector<std::string>& a, const std::string& i, const std::function<void(std::string_view)>& l) override { return o_.run(a, i, l); }
        bool write(const std::string& p, const std::string& s) override { return o_.write(p, s); }
        void publish(const Status& s) override { if (s.state == Status::State::Running) o_.publish(s); }
        void log(const std::string& l) override { o_.log(l); }
        bool cancelled() override { return o_.cancelled(); }
    private:
        Ops& o_;
    } held(ops);
    st = install::execute(steps, held, back);
    if (st.state == Status::State::Done && ask->what == Ask::What::Check) {
        st.state = Status::State::Running;
        st = watch(ops, st);
        if (st.state == Status::State::Cancelled)
            for (const auto& a : back) (void)ops.run(a, {}, [](std::string_view) {});
    }
    if (st.state == Status::State::Done && ask->what == Ask::What::Copy) {
        st.state = Status::State::Running;
        st = copyHome(ops, st, *ask);
    }
    if (erase && st.state == Status::State::Done) {
        st.state = Status::State::Running;
        st = eraseAll(ops, st, when, ask->quick);
    }
    closeAll(ops);
    ops.publish(st);
    return st.state == Status::State::Done ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view what = argc == 2 ? argv[1] : "";
    if (what != "look" && what != "disk" && what != "unlock" && what != "run") {
        std::fprintf(stderr, "usage: xrecoverd look | disk | unlock | run   (all but look read standard input)\n");
        return 2;
    }
    if (const char* d = std::getenv("FBX_RECOVERY_DRY"); d && *d == '/' && ::geteuid() != 0 && ::getuid() != 0) g_dry = d;
    if (g_dry.empty() && (::geteuid() != 0 || ::access(kMark, F_OK) != 0)) {
        std::fprintf(stderr, "xrecoverd: only root, and only in Recovery: nothing done\n");
        return 1;
    }
    struct sigaction sa{};
    sa.sa_handler = install::onTerm;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);
    ::umask(022);
    // One at a time: two would let go of each other's disk.
    const int lock = ::open(at(".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || ::flock(lock, LOCK_EX | LOCK_NB) != 0) {
        std::fprintf(stderr, "xrecoverd: another one is at work\n");
        return 3;
    }
    const std::string log = g_dry.empty() ? "/var/log/freebsdx-recovery" : at("");
    Ops ops(at(what == "run" ? "" : ".look"), log + (what == "run" ? ".log" : "-look.log"));
    return what == "look" ? look(ops) : what == "disk" ? openTheDisk(ops) : what == "unlock" ? unlock(ops) : run(ops);
}
