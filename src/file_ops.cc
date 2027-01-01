#include "xserver/file_ops.h"
#include "xserver/path_policy.h"
#include <mutex>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>

namespace fbx::xserver::fileops {

namespace {

constexpr int kFolder = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr int kDeepest = 200;          // folders in folders (each holds two files open)

std::string real(const std::string& path) {
    char out[PATH_MAX];
    return !path.empty() && path.size() < PATH_MAX && ::realpath(path.c_str(), out) ? out : std::string{};
}

// "/a/b" → "/a", "b".
std::pair<std::string, std::string> split(const std::string& path) {
    const size_t at = path.rfind('/');
    if (at == std::string::npos) return {{}, path};
    return {at == 0 ? "/" : path.substr(0, at), path.substr(at + 1)};
}
std::string join(const std::string& dir, const std::string& name) { return dir == "/" ? "/" + name : dir + "/" + name; }

bool look(int dir, const std::string& name, struct stat& st) { return ::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0; }

// Closes itself; "." and ".." left out. nullptr at the end (errno 0) or on an error.
class Reader {
public:
    explicit Reader(int dir) {
        const int fd = ::openat(dir, ".", kFolder);
        d_ = fd >= 0 ? ::fdopendir(fd) : nullptr;
        if (!d_ && fd >= 0) ::close(fd);
    }
    ~Reader() { if (d_) ::closedir(d_); }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    explicit operator bool() const { return d_ != nullptr; }
    const char* next() {
        for (;;) {
            errno = 0;
            const dirent* e = ::readdir(d_);
            if (!e) return nullptr;
            if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) return e->d_name;
        }
    }
private:
    DIR* d_ = nullptr;
};

// All the names first: what's done to them doesn't disturb the reading.
int names(int dir, std::vector<std::string>& out) {
    Reader r(dir);
    if (!r) return errno ? errno : EIO;
    while (const char* n = r.next()) out.emplace_back(n);
    return errno;
}

// Gives what's at from/name the new name, unless something has it: EEXIST.
int renameNew(int from, const std::string& name, int to, const std::string& new_name) {
    if (::renameat2(from, name.c_str(), to, new_name.c_str(), AT_RENAME_NOREPLACE) == 0) return 0;
    const int e = errno;
    if (e != EOPNOTSUPP && e != EINVAL && e != ENOSYS) return e;
    // A file system that can't promise it (or EINVAL for its own reasons: the plain
    // rename then says the same).
    struct stat st{};
    if (look(to, new_name, st)) return EEXIST;
    return ::renameat(from, name.c_str(), to, new_name.c_str()) == 0 ? 0 : errno;
}

// A file as it was when it was copied.
struct Seen { timespec mtime; off_t size; };
using Copied = std::map<std::pair<dev_t, ino_t>, Seen>;
bool same(const struct stat& st, const Seen& s) {
    return st.st_size == s.size && st.st_mtim.tv_sec == s.mtime.tv_sec && st.st_mtim.tv_nsec == s.mtime.tv_nsec;
}

// Deletes what's at dir/name with all that's in it, on that one file system; links as
// links. With `only`, just the files in it that are as they were copied, so one that
// came or changed since stays, and the folders it's in: ENOTEMPTY.
int removeTree(int dir, const std::string& name, dev_t dev, const Copied* only, const std::atomic<bool>* stop, int depth = 0) {
    if (stop && stop->load()) return ECANCELED;
    struct stat st{};
    if (!look(dir, name, st)) return errno == ENOENT ? 0 : errno;
    if (st.st_dev != dev) return EBUSY;                         // another drive, mounted there
    if (!S_ISDIR(st.st_mode)) {
        if (only) {
            const auto it = only->find({st.st_dev, st.st_ino});
            if (it == only->end() || !same(st, it->second)) return ENOTEMPTY;
        }
        return ::unlinkat(dir, name.c_str(), 0) == 0 || errno == ENOENT ? 0 : errno;
    }
    if (depth > kDeepest) return ELOOP;
    if ((st.st_mode & 0700) != 0700) (void)::fchmodat(dir, name.c_str(), 0700, AT_SYMLINK_NOFOLLOW);
    UniqueFd fd(::openat(dir, name.c_str(), kFolder));
    if (!fd.isValid()) return errno;
    struct stat now{};
    if (::fstat(fd.get(), &now) != 0 || now.st_dev != dev) return EBUSY;
    std::vector<std::string> in;
    if (const int e = names(fd.get(), in)) return e;
    int first = 0;
    for (const auto& n : in) {
        const int e = removeTree(fd.get(), n, dev, only, stop, depth + 1);
        if (e && !first) first = e;
        if (e == ECANCELED) return e;
    }
    if (::unlinkat(dir, name.c_str(), AT_REMOVEDIR) == 0 || errno == ENOENT) return 0;
    return first ? first : errno;
}

// One job's copying: how far it is, and what it has copied.
class Copier {
public:
    Copier(const Hooks& hooks, Progress& progress, bool moving) : hooks_(hooks), progress_(progress), moving_(moving) {}

    Copied copied;             // (for a move: what may be deleted after)
    uint32_t left_out = 0;     // sockets, devices

    // The copy's own top folder: not to be copied into itself.
    int tree(int from, const std::string& name, int to, const std::string& new_name, int depth = 0) {
        if (stopped()) return ECANCELED;
        struct stat st{};
        if (!look(from, name, st)) return errno;
        if (S_ISLNK(st.st_mode)) return link(from, name, st, to, new_name);
        if (S_ISREG(st.st_mode)) return file(from, name, to, new_name);
        if (!S_ISDIR(st.st_mode)) {
            if (depth == 0) return EFTYPE;
            ++left_out;
            return 0;
        }
        if (depth > kDeepest) return ELOOP;
        if (depth > 0 && st.st_dev == top_dev_ && st.st_ino == top_ino_) return EINVAL;
        UniqueFd in(::openat(from, name.c_str(), kFolder));
        if (!in.isValid()) return errno;
        if (::mkdirat(to, new_name.c_str(), 0700) != 0) return errno;
        UniqueFd out(::openat(to, new_name.c_str(), kFolder));
        if (!out.isValid()) return errno;
        if (depth == 0) {
            struct stat top{};
            if (::fstat(out.get(), &top) != 0) return errno;
            top_dev_ = top.st_dev;
            top_ino_ = top.st_ino;
        }
        std::vector<std::string> inside;
        if (const int e = names(in.get(), inside)) return e;
        for (const auto& n : inside)
            if (const int e = tree(in.get(), n, out.get(), n, depth + 1)) return e;
        finish(out.get(), st);
        return 0;
    }

private:
    [[nodiscard]] bool stopped() const { return hooks_.stop && hooks_.stop->load(); }

    static void finish(int fd, const struct stat& st) {          // (a FAT drive has no modes: no matter)
        (void)::fchmod(fd, st.st_mode & 0777);                   // never set-user-ID
        const timespec times[2] = {st.st_atim, st.st_mtim};
        (void)::futimens(fd, times);
    }

    int link(int from, const std::string& name, const struct stat& st, int to, const std::string& new_name) {
        char target[PATH_MAX];
        const ssize_t n = ::readlinkat(from, name.c_str(), target, sizeof(target) - 1);
        if (n < 0) return errno;
        target[n] = '\0';
        if (::symlinkat(target, to, new_name.c_str()) != 0) return errno;
        if (moving_) copied[{st.st_dev, st.st_ino}] = {st.st_mtim, st.st_size};
        return 0;
    }

    int file(int from, const std::string& name, int to, const std::string& new_name) {
        UniqueFd in(::openat(from, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!in.isValid()) return errno;
        struct stat st{};
        if (::fstat(in.get(), &st) != 0) return errno;
        if (!S_ISREG(st.st_mode)) return EFTYPE;
        UniqueFd out(::openat(to, new_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!out.isValid()) return errno;
        bool by_kernel = true;
        for (;;) {
            if (stopped()) return ECANCELED;
            ssize_t n;
            if (by_kernel) {
                n = ::copy_file_range(in.get(), nullptr, out.get(), nullptr, 4u << 20, 0);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EINVAL || errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP)) { by_kernel = false; continue; }
            } else {
                n = byHand(in.get(), out.get());
            }
            if (n < 0) return errno;
            if (n == 0) break;
            progress_.bytes += static_cast<uint64_t>(n);
            if (hooks_.progress) hooks_.progress(progress_);
        }
        finish(out.get(), st);
        if (moving_) {                                           // the original goes after this
            if (::fsync(out.get()) != 0) return errno;
            struct stat now{};
            const Seen was{st.st_mtim, st.st_size};
            if (::fstat(in.get(), &now) != 0 || !same(now, was)) return ESTALE;
            copied[{st.st_dev, st.st_ino}] = was;
        }
        const int fd = out.release();
        return ::close(fd) == 0 ? 0 : errno;
    }

    ssize_t byHand(int in, int out) {
        if (buffer_.empty()) buffer_.resize(1u << 20);
        ssize_t n;
        do n = ::read(in, buffer_.data(), buffer_.size()); while (n < 0 && errno == EINTR);
        for (ssize_t put = 0; put < n;) {
            const ssize_t w = ::write(out, buffer_.data() + put, static_cast<size_t>(n - put));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { if (w == 0) errno = EIO; return -1; }
            put += w;
        }
        return n;
    }

    const Hooks& hooks_;
    Progress& progress_;
    const bool moving_;
    dev_t top_dev_ = 0;
    ino_t top_ino_ = 0;
    std::vector<char> buffer_;
};

uint64_t bytesIn(int dir, const std::string& name, const std::atomic<bool>* stop, int depth = 0) {
    struct stat st{};
    if ((stop && stop->load()) || depth > kDeepest || !look(dir, name, st)) return 0;
    if (S_ISREG(st.st_mode)) return static_cast<uint64_t>(st.st_size);
    if (!S_ISDIR(st.st_mode)) return 0;
    UniqueFd fd(::openat(dir, name.c_str(), kFolder));
    std::vector<std::string> in;
    if (!fd.isValid() || names(fd.get(), in) != 0) return 0;
    uint64_t sum = 0;
    for (const auto& n : in) sum += bytesIn(fd.get(), n, stop, depth + 1);
    return sum;
}

std::string freeName(int dir, const std::string& name, bool folder) {
    struct stat st{};
    for (unsigned n = 2; n < 10000; ++n)
        if (std::string s = numbered(name, n, folder); !look(dir, s, st)) return s;
    return {};
}

constexpr const char* kPart = ".fbx-part-";
std::string hiddenName() {
    static std::atomic<unsigned> count{0};
    return kPart + std::to_string(::getpid()) + "-" + std::to_string(++count);
}

// ── The Trash ────────────────────────────────────────────────────────────────
// As freedesktop.org's Trash specification has it, so other programs' Trash is the
// same one: ~/.local/share/Trash, and .Trash-<uid> at the top of another drive, each
// with files/<name> and info/<name>.trashinfo.

struct TrashCan {
    UniqueFd    files, info;
    std::string path;          // of files/
    std::string top;           // what its paths are relative to; "" for home's
    dev_t       dev = 0;
};

std::string homeTrash(const Areas& a) { return a.home() + "/.local/share/Trash"; }
std::string driveTrash(const std::string& top) { return join(top, ".Trash-" + std::to_string(::getuid())); }

bool isTrash(const Areas& areas, const std::string& path) {
    if (pathpolicy::inside(path, homeTrash(areas)) || pathpolicy::inside(path, real(homeTrash(areas)))) return true;
    return path.find("/.Trash-" + std::to_string(::getuid()) + "/") != std::string::npos ||
           path.ends_with("/.Trash-" + std::to_string(::getuid()));
}

int openCan(int at, TrashCan& can, bool make, mode_t never) {
    struct stat st{};
    // (/tmp is everyone's: somebody else may have put one there.)
    if (::fstat(at, &st) != 0 || st.st_uid != ::getuid() || (st.st_mode & never)) return EPERM;
    can.dev = st.st_dev;
    for (const char* part : {"files", "info"}) {
        if (make && ::mkdirat(at, part, 0700) != 0 && errno != EEXIST) return errno;
        (std::strcmp(part, "files") == 0 ? can.files : can.info) = UniqueFd(::openat(at, part, kFolder));
    }
    return can.files.isValid() && can.info.isValid() ? 0 : ENOENT;
}

int homeCan(const Areas& areas, TrashCan& can, bool make) {
    if (make) {
        std::string p = areas.home();
        for (const char* part : {".local", "share", "Trash"}) {
            p += std::string("/") + part;
            if (::mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) return errno;
        }
    }
    int e = 0;
    const Dir d = areas.open(homeTrash(areas), true, e);
    if (!d.fd.isValid()) return e;
    can.path = d.path + "/files";
    can.top.clear();
    return openCan(d.fd.get(), can, make, 0);
}

int driveCan(const Areas& areas, const std::string& top, TrashCan& can, bool make) {
    int e = 0;
    const Dir d = areas.open(top, true, e);
    if (!d.fd.isValid()) return e;
    const std::string name = split(driveTrash(top)).second;
    if (make && ::mkdirat(d.fd.get(), name.c_str(), 0700) != 0 && errno != EEXIST) return errno;
    const UniqueFd fd(::openat(d.fd.get(), name.c_str(), kFolder));
    if (!fd.isValid()) return errno;
    can.path = driveTrash(d.path) + "/files";
    can.top = d.path;
    return openCan(fd.get(), can, make, 022);
}

// The one for what's in `dir`: on its own file system, so it's only renamed.
int canFor(const Areas& areas, const Dir& dir, dev_t dev, TrashCan& can) {
    struct stat home{};
    if (::stat(areas.home().c_str(), &home) == 0 && home.st_dev == dev) {
        if (const int e = homeCan(areas, can, true); e || can.dev == dev) return e;
    }
    struct statfs fs{};
    if (::fstatfs(dir.fd.get(), &fs) != 0) return errno;
    const std::string mount = real(fs.f_mntonname);
    return driveCan(areas, pathpolicy::inside(mount, dir.area) ? mount : dir.area, can, true);
}

// Every one there is.
std::vector<TrashCan> cans(const Areas& areas) {
    std::vector<TrashCan> out;
    TrashCan home;
    if (homeCan(areas, home, false) == 0) out.push_back(std::move(home));
    std::set<std::string> tops;
    for (const auto& a : areas.all())
        if (a.writable && a.path != areas.home()) tops.insert(a.path);
    int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 8);
    n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
    for (int i = 0; i < n; ++i)
        for (const auto& a : areas.all())
            if (a.writable && pathpolicy::inside(all[static_cast<size_t>(i)].f_mntonname, a.path)) tops.insert(all[static_cast<size_t>(i)].f_mntonname);
    for (const auto& top : tops) {
        TrashCan can;
        if (driveCan(areas, top, can, false) == 0) out.push_back(std::move(can));
    }
    return out;
}

std::string shorter(std::string s, size_t most) {
    if (s.size() <= most) return s;
    while (most > 0 && (static_cast<unsigned char>(s[most]) & 0xC0) == 0x80) --most;   // not inside a letter
    return s.substr(0, most);
}

// What's at dir/name now, as `what` was done to it.
void note(std::vector<Change>* done, Change::What what, const std::string& from, int dir, const std::string& to_folder, const std::string& name) {
    struct stat st{};
    if (!done || !look(dir, name, st)) return;
    Change c;
    c.what = what;
    c.from = from;
    c.to = join(to_folder, name);
    c.dev = st.st_dev;
    c.ino = st.st_ino;
    c.size = st.st_size;
    c.mtime = st.st_mtim;
    (void)::clock_gettime(CLOCK_REALTIME, &c.when);
    done->push_back(std::move(c));
}

int toTrash(const Areas& areas, const Dir& dir, const std::string& name, std::vector<Change>* done = nullptr) {
    struct stat st{};
    if (!look(dir.fd.get(), name, st)) return errno;
    if (isTrash(areas, join(dir.path, name))) return EINVAL;
    if (st.st_dev != dir.dev) return EBUSY;                      // a drive, mounted there
    TrashCan can;
    if (const int e = canFor(areas, dir, st.st_dev, can)) return e;
    std::string where = join(dir.path, name);
    if (!can.top.empty()) where = where.substr(can.top == "/" ? 1 : can.top.size() + 1);
    char when[32];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    ::localtime_r(&now, &tm);
    std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%S", &tm);
    const std::string text = "[Trash Info]\nPath=" + percentEncode(where) + "\nDeletionDate=" + when + "\n";

    const std::string base = shorter(name, 255 - 10 - 8);        // ".trashinfo", " (9999)"
    for (unsigned n = 1; n < 10000; ++n) {
        const std::string as = n == 1 ? base : numbered(base, n, S_ISDIR(st.st_mode));
        const std::string note = as + ".trashinfo";
        // The note first, and only if it's new: that takes the name.
        UniqueFd fd(::openat(can.info.get(), note.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!fd.isValid()) {
            if (errno == EEXIST) continue;
            return errno;
        }
        int e = ::write(fd.get(), text.data(), text.size()) == static_cast<ssize_t>(text.size()) ? 0 : (errno ? errno : ENOSPC);
        if (!e) e = renameNew(dir.fd.get(), name, can.files.get(), as);
        if (!e) {
            fileops::note(done, Change::What::Trashed, join(dir.path, name), can.files.get(), can.path, as);
            return 0;
        }
        (void)::unlinkat(can.info.get(), note.c_str(), 0);
        if (e != EEXIST) return e;
    }
    return EEXIST;
}

// Where the thing called `name` in the can was, or "".
std::string originOf(const TrashCan& can, const std::string& name, int64_t* when = nullptr) {
    const UniqueFd fd(::openat(can.info.get(), (name + ".trashinfo").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st{};
    if (!fd.isValid() || ::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
    std::string text(16384, '\0');
    const ssize_t n = ::read(fd.get(), text.data(), text.size());
    if (n <= 0) return {};
    text.resize(static_cast<size_t>(n));
    if (when) *when = st.st_mtim.tv_sec;
    const size_t at = text.find("\nPath=");
    if (at == std::string::npos) return {};
    std::string p = percentDecode(text.substr(at + 6, text.find('\n', at + 6) - at - 6));
    if (p.empty() || p.find('\0') != std::string::npos) return {};
    if (p[0] != '/') p = can.top.empty() ? std::string{} : join(can.top, p);
    for (size_t i = 0; i < p.size();) {                          // no "..": it says where, plainly
        const size_t end = std::min(p.find('/', i), p.size());
        if (const std::string part = p.substr(i, end - i); part == ".." || part == ".") return {};
        i = end + 1;
    }
    return p;
}

// The folder a thing goes back to, made again if it's gone.
Dir openMaking(const Areas& areas, const std::string& path, int& error) {
    Dir d = areas.open(path, true, error);
    if (d.fd.isValid() || error != ENOENT) return d;
    const auto [parent, name] = split(path);
    if (parent.empty() || parent == path || !goodName(name)) return d;
    Dir up = openMaking(areas, parent, error);
    if (!up.fd.isValid()) return up;
    if (::mkdirat(up.fd.get(), name.c_str(), 0755) != 0 && errno != EEXIST) { error = errno; return {}; }
    return areas.open(join(up.path, name), true, error);
}

// ── Putting things where they go ─────────────────────────────────────────────

struct Job {
    const Areas& areas;
    const Hooks& hooks;
    Outcome out;
    Progress progress;

    [[nodiscard]] bool stopped() {
        if (hooks.stop && hooks.stop->load()) out.stopped = true;
        return out.stopped;
    }
    void count(const std::string& name, int e) {
        if (e == 0) { ++out.done; return; }
        if (e == ECANCELED) { out.stopped = true; return; }
        if (out.failed++ == 0) { out.failed_name = name; out.error = e; }
    }
    void step(const std::string& name) {
        ++progress.item;
        progress.name = name;
        if (hooks.progress) hooks.progress(progress);
    }

    // One that was made in hiding, on the same file system, gets its name.
    int reveal(int from, const std::string& name, const Dir& to, std::string as) {
        struct stat st{}, old{};
        if (!look(from, name, st)) return errno;
        const bool folder = S_ISDIR(st.st_mode);
        bool replace = false;
        if (look(to.fd.get(), as, old)) {
            switch (hooks.ask ? hooks.ask(as, S_ISDIR(old.st_mode)) : Choice::KeepBoth) {
                case Choice::Replace:  replace = true; break;
                case Choice::KeepBoth: as = freeName(to.fd.get(), as, folder); break;
                case Choice::Skip:     return -1;
                default:               return ECANCELED;
            }
        }
        if (as.empty()) return EEXIST;
        std::vector<Change> done;
        const int e = land(from, name, to, as, folder, replace, done);
        if (!e) note(&done, Change::What::Copied, {}, to.fd.get(), to.path, as);
        return keep(done, e);
    }

    // One thing, from `from`/`name` to `to`/`as`: 0, an errno, or ECANCELED. -1: skipped.
    int put(const Dir& from, const std::string& name, const Dir& to, std::string as, bool moving) {
        struct stat st{};
        if (!look(from.fd.get(), name, st)) return errno;
        if (moving && st.st_dev != from.dev) return EBUSY;                   // a drive, mounted there
        const bool folder = S_ISDIR(st.st_mode);
        const std::string here = join(from.path, name);
        if (folder && pathpolicy::inside(to.path, here)) return EINVAL;      // into itself
        const bool same_place = from.path == to.path && name == as;
        if (same_place && moving) return 0;                                  // it's there

        bool replace = false;
        struct stat old{};
        if (same_place) {
            as = freeName(to.fd.get(), as, folder);
        } else if (look(to.fd.get(), as, old)) {
            switch (hooks.ask ? hooks.ask(as, S_ISDIR(old.st_mode)) : Choice::Skip) {
                case Choice::Replace:
                    if (pathpolicy::inside(here, join(to.path, as))) return EINVAL;   // it's in there
                    replace = true;
                    break;
                case Choice::KeepBoth: as = freeName(to.fd.get(), as, folder); break;
                case Choice::Skip:     return -1;
                default:               return ECANCELED;
            }
        }
        if (as.empty()) return EEXIST;

        std::vector<Change> done;
        if (moving && st.st_dev == to.dev) {
            const int e = land(from.fd.get(), name, to, as, folder, replace, done);
            if (!e) note(&done, Change::What::Moved, here, to.fd.get(), to.path, as);
            if (e != EXDEV) return keep(done, e);
        }
        Copier c(hooks, progress, moving);
        const std::string part = hiddenName();
        int e = c.tree(from.fd.get(), name, to.fd.get(), part);
        if (!e && moving && c.left_out) e = EFTYPE;                          // it can't all come along
        if (!e) e = land(to.fd.get(), part, to, as, folder, replace && done.empty(), done);
        if (e) {
            (void)removeTree(to.fd.get(), part, to.dev, nullptr, nullptr);
            return keep(done, e);
        }
        note(&done, moving ? Change::What::Moved : Change::What::Copied, here, to.fd.get(), to.path, as);
        // It's all there, and on the disk. (Not stopped halfway now.)
        if (moving) {
            (void)::fsync(to.fd.get());
            // (Some of it still there as well: putting it back isn't one step then.)
            if (const int left = removeTree(from.fd.get(), name, st.st_dev, &c.copied, nullptr)) return left;
        }
        return keep(done, 0);
    }

private:
    // What was done stays noted, also when it ended halfway: the one that made room is
    // in the Trash then.
    int keep(std::vector<Change>& done, int e) {
        for (auto& c : done) {
            if (c.what == Change::What::Trashed && !e) c.aside = true;
            out.changes.push_back(std::move(c));
        }
        return e;
    }

    // `as` comes back as the name it got.
    int land(int from, const std::string& name, const Dir& to, std::string& as, bool folder, bool replace, std::vector<Change>& done) {
        if (replace)
            if (const int e = toTrash(areas, to, as, &done); e && e != ENOENT) return e;
        for (int tries = 0; tries < 20; ++tries) {
            const int e = renameNew(from, name, to.fd.get(), as);
            if (e != EEXIST) return e;
            as = freeName(to.fd.get(), as, folder);              // (it came just now)
            if (as.empty()) break;
        }
        return EEXIST;
    }
};

Outcome copyOrMove(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks, bool moving) {
    Job job{areas, hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    int e = 0;
    const Dir to = areas.open(folder, true, e);
    if (to.fd.isValid() && isTrash(areas, to.path)) e = EPERM;
    if (!to.fd.isValid() || e) {
        job.count(split(folder).second, e);
        return job.out;
    }
    struct Item { Dir dir; std::string name; int error; };
    std::vector<Item> all;
    std::map<std::string, size_t> parents;                      // (one folder open, however many are in it)
    for (const auto& path : items) {
        auto [parent, name] = split(path);
        int bad = goodName(name) ? 0 : EINVAL;
        Dir d = bad ? Dir{} : areas.open(parent, false, bad);
        if (d.fd.isValid() && moving && !d.writable) bad = EROFS;
        if (d.fd.isValid() && moving && isTrash(areas, d.path)) bad = EPERM;   // (it's put back instead)
        // With other drives involved it's the bytes that take the time.
        struct stat st{};
        if (!bad && look(d.fd.get(), name, st) && !(moving && st.st_dev == to.dev)) job.progress.total += bytesIn(d.fd.get(), name, hooks.stop);
        if (all.size() >= 64) d.fd = UniqueFd{};                // opened again when it's its turn
        all.push_back({std::move(d), name, bad});
        if (job.stopped()) return job.out;
    }
    for (size_t i = 0; i < all.size() && !job.stopped(); ++i) {
        auto& it = all[i];
        job.step(it.name);
        int bad = it.error;
        if (!bad && !it.dir.fd.isValid()) it.dir = areas.open(split(items[i]).first, false, bad);
        const int r = bad ? bad : job.put(it.dir, it.name, to, it.name, moving);
        it.dir.fd = UniqueFd{};
        if (r == -1) ++job.out.skipped;
        else job.count(it.name, r);
        if (r == ENOSPC || r == EDQUOT) break;                   // the rest won't fit either
    }
    return job.out;
}

}  // namespace

// ── Names ────────────────────────────────────────────────────────────────────

bool goodName(const std::string& n) noexcept {
    return !n.empty() && n.size() <= 255 && n != "." && n != ".." && n.find('/') == std::string::npos && n.find('\0') == std::string::npos;
}

std::string numbered(const std::string& name, unsigned n, bool folder) {
    size_t dot = folder ? std::string::npos : name.rfind('.');
    if (dot == 0) dot = std::string::npos;                       // ".profile" has no ending
    if (dot != std::string::npos && dot > 4 && name.compare(dot - 4, 4, ".tar") == 0) dot -= 4;
    std::string end = dot == std::string::npos ? "" : name.substr(dot);
    if (end.size() > 32) end.clear(), dot = std::string::npos;   // a sentence with a full stop
    const std::string number = " (" + std::to_string(n) + ")";
    return shorter(name.substr(0, dot), 255 - number.size() - end.size()) + number + end;
}

std::string percentEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || std::strchr("/-_.~", c)) {
            if (c) { out += c; continue; }
        }
        out += '%';
        out += hex[u >> 4];
        out += hex[u & 15];
    }
    return out;
}

std::string percentDecode(const std::string& s) {
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
            out += static_cast<char>(digit(s[i + 1]) * 16 + digit(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

// ── Where ────────────────────────────────────────────────────────────────────

Areas::Areas(std::string home, std::vector<Area> others) : home_(real(home)) {
    if (!home_.empty() && home_ != "/") areas_.push_back({home_, true, {}});
    for (auto& a : others) {
        a.path = real(a.path);
        // All of the computer is an area only to be read, whatever was asked for it.
        if (a.path == "/") a.writable = false;
        if (!a.path.empty()) areas_.push_back(std::move(a));
    }
}

const Area* Areas::innermost(const std::string& at) const {
    const Area* in = nullptr;
    for (const auto& a : areas_) {
        if (!pathpolicy::inside(at, a.path) || (in && a.path.size() <= in->path.size())) continue;
        if (!a.only.empty() && at != a.path) {                   // …/snapshot/<its name>/me…
            const size_t end = at.find('/', a.path.size() + 1);
            if (end == std::string::npos || !pathpolicy::inside(at.substr(end), a.only)) continue;
        }
        in = &a;
    }
    return in;
}

bool Areas::covers(const std::string& path) const {
    const std::string at = path.empty() || path[0] != '/' ? std::string{} : real(path);
    return !at.empty() && innermost(at);
}

Dir Areas::open(const std::string& path, bool write, int& error) const {
    const std::string at = path.empty() || path[0] != '/' ? std::string{} : real(path);
    if (at.empty()) {
        error = path.empty() || path[0] != '/' ? EINVAL : errno ? errno : ENOENT;
        return {};
    }
    const Area* in = innermost(at);
    if (!in) { error = EACCES; return {}; }
    if (write && !in->writable) { error = EROFS; return {}; }
    UniqueFd fd(::open(in->path.c_str(), kFolder));
    if (fd.isValid() && at != in->path)   // ("/" has no "/" after it to step over)
        fd = UniqueFd(::openat(fd.get(), at.c_str() + (in->path == "/" ? 1 : in->path.size() + 1), kFolder | O_RESOLVE_BENEATH));
    struct stat st{};
    if (!fd.isValid() || ::fstat(fd.get(), &st) != 0) { error = errno; return {}; }
    error = 0;
    return {std::move(fd), at, in->path, in->writable, st.st_dev};
}

static std::mutex g_test_mutex;
static std::vector<Drive> g_test_drives;
void setTestDrives(std::vector<Drive> made_up) {
    std::lock_guard lock(g_test_mutex);
    g_test_drives = std::move(made_up);
}

std::vector<Drive> drives() {
    std::vector<Drive> out;
    { std::lock_guard lock(g_test_mutex); out = g_test_drives; }
    int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 8);
    n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
    for (int i = 0; i < n; ++i) {
        const auto& fs = all[static_cast<size_t>(i)];
        const std::string at = fs.f_mntonname;
        // One that was pulled out stays mounted until the computer starts again, with nothing in it.
        const std::string_view from = fs.f_mntfromname;
        if (from.starts_with("/dev/") && ::access(fs.f_mntfromname, F_OK) != 0) continue;
        if (at.rfind("/media/", 0) == 0 && at.size() > 7) out.push_back({at.substr(7), at, (fs.f_flags & MNT_RDONLY) == 0});
    }
    return out;
}

bool administers() {
    if (::geteuid() == 0 || ::getegid() == 0) return true;      // (wheel is group 0)
    gid_t in[NGROUPS_MAX + 1];
    const int n = ::getgroups(static_cast<int>(std::size(in)), in);
    return std::any_of(in, in + std::max(0, n), [](gid_t g) { return g == 0; });
}

Areas usersAreas() { return usersAreas(administers()); }

Areas usersAreas(bool everything) {
    const char* h = std::getenv("HOME");
    const std::string home = real(h ? h : "");
    std::vector<Area> others{{"/tmp", true, {}}};
    for (const auto& d : drives()) others.push_back({d.path, d.writable, {}});
    struct statfs fs{};
    if (!home.empty() && ::statfs(home.c_str(), &fs) == 0 && std::strcmp(fs.f_fstypename, "zfs") == 0) {
        const std::string on = std::strcmp(fs.f_mntonname, "/") == 0 ? "" : fs.f_mntonname;
        others.push_back({on + "/.zfs/snapshot", false, home.substr(on.size())});
    }
    // What the account itself may read, and no more: every folder is opened as this user.
    if (everything) others.push_back({"/", false, {}});
    return {home, std::move(others)};
}

// ── The operations ───────────────────────────────────────────────────────────

int list(const Areas& areas, const std::string& path, std::vector<Entry>& out, bool hidden) {
    int e = 0;
    const Dir d = areas.open(path, false, e);
    if (!d.fd.isValid()) return e;
    std::vector<std::string> in;
    if ((e = names(d.fd.get(), in)) != 0) return e;
    for (auto& n : in) {
        if (n[0] == '.' && (!hidden || n.starts_with(kPart))) continue;   // (a copy being made is never shown)
        struct stat st{};
        if (!look(d.fd.get(), n, st)) continue;                  // just gone
        Entry x;
        x.link = S_ISLNK(st.st_mode);
        if (x.link) {
            struct stat to{};
            if (::fstatat(d.fd.get(), n.c_str(), &to, 0) == 0) st = to;
        }
        x.kind = S_ISDIR(st.st_mode) ? Kind::Folder : S_ISREG(st.st_mode) ? Kind::File : Kind::Other;
        x.size = x.kind == Kind::File ? st.st_size : 0;
        x.mtime = st.st_mtim.tv_sec;
        x.name = std::move(n);
        out.push_back(std::move(x));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
        const bool fa = a.kind == Kind::Folder, fb = b.kind == Kind::Folder;
        return fa != fb ? fa : a.name < b.name;
    });
    return 0;
}

int listTrash(const Areas& areas, std::vector<Entry>& out) {
    for (const auto& can : cans(areas)) {
        std::vector<std::string> in;
        if (names(can.files.get(), in) != 0) continue;
        for (const auto& n : in) {
            struct stat st{};
            if (!look(can.files.get(), n, st)) continue;
            Entry x;
            x.kind = S_ISDIR(st.st_mode) ? Kind::Folder : S_ISREG(st.st_mode) ? Kind::File : Kind::Other;
            x.link = S_ISLNK(st.st_mode);
            x.size = x.kind == Kind::File ? st.st_size : 0;
            x.mtime = st.st_ctim.tv_sec;
            x.origin = originOf(can, n, &x.mtime);               // when it was put there
            x.name = x.origin.empty() ? n : split(x.origin).second;
            x.path = join(can.path, n);
            out.push_back(std::move(x));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.mtime != b.mtime ? a.mtime > b.mtime : a.name < b.name; });
    return 0;
}

int rename(const Areas& areas, const std::string& item, const std::string& name, std::vector<Change>* done) {
    const auto [parent, old] = split(item);
    if (!goodName(old) || !goodName(name)) return name.size() > 255 ? ENAMETOOLONG : EINVAL;
    int e = 0;
    const Dir d = areas.open(parent, true, e);
    if (!d.fd.isValid()) return e;
    if (isTrash(areas, d.path)) return EPERM;
    if (old == name) return 0;
    struct stat a{}, b{};
    if (!look(d.fd.get(), old, a)) return errno;
    // "photo" to "Photo" where those are one name (a FAT drive).
    if (look(d.fd.get(), name, b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_nlink == 1)
        e = ::renameat(d.fd.get(), old.c_str(), d.fd.get(), name.c_str()) == 0 ? 0 : errno;
    else
        e = renameNew(d.fd.get(), old, d.fd.get(), name);
    if (!e) note(done, Change::What::Renamed, join(d.path, old), d.fd.get(), d.path, name);
    return e;
}

int makeFolder(const Areas& areas, const std::string& parent, std::string& name, std::vector<Change>* done) {
    if (!goodName(name)) return name.size() > 255 ? ENAMETOOLONG : EINVAL;
    int e = 0;
    const Dir d = areas.open(parent, true, e);
    if (!d.fd.isValid()) return e;
    if (isTrash(areas, d.path)) return EPERM;
    const std::string wanted = name;
    for (unsigned n = 2; n < 10000; ++n) {
        if (::mkdirat(d.fd.get(), name.c_str(), 0755) == 0) {
            note(done, Change::What::Made, {}, d.fd.get(), d.path, name);
            return 0;
        }
        if (errno != EEXIST) return errno;
        name = numbered(wanted, n, true);
    }
    return EEXIST;
}

int makeFile(const Areas& areas, const std::string& parent, std::string& name) {
    if (!goodName(name)) return name.size() > 255 ? ENAMETOOLONG : EINVAL;
    int e = 0;
    const Dir d = areas.open(parent, true, e);
    if (!d.fd.isValid()) return e;
    if (isTrash(areas, d.path)) return EPERM;
    const std::string wanted = name;
    for (unsigned n = 2; n < 10000; ++n) {
        const UniqueFd fd(::openat(d.fd.get(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644));
        if (fd.isValid()) return 0;
        if (errno != EEXIST) return errno;
        name = numbered(wanted, n, false);
    }
    return EEXIST;
}

int readPicture(const Areas& areas, const std::string& path, std::string& bytes) {
    const auto [folder, name] = split(path);
    if (!goodName(name)) return EINVAL;
    int e = 0;
    const Dir d = areas.open(folder, false, e);
    if (!d.fd.isValid()) return e;
    const UniqueFd fd(::openat(d.fd.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd.isValid()) return errno;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) return errno;
    if (!S_ISREG(st.st_mode)) return EFTYPE;
    if (st.st_size < 8 || st.st_size > kMostPicture) return EFBIG;
    bytes.resize(static_cast<size_t>(st.st_size));
    for (size_t at = 0; at < bytes.size();) {
        const ssize_t n = ::pread(fd.get(), bytes.data() + at, bytes.size() - at, static_cast<off_t>(at));
        if (n <= 0) { bytes.clear(); return n < 0 ? errno : EIO; }
        at += static_cast<size_t>(n);
    }
    const auto u = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    const bool png = u(0) == 0x89 && bytes.compare(1, 3, "PNG") == 0, jpeg = u(0) == 0xFF && u(1) == 0xD8 && u(2) == 0xFF;
    if (!png && !jpeg) { bytes.clear(); return EFTYPE; }
    return 0;
}

int stage(const Areas& areas, const std::string& folder, Staging& out) {
    int e = 0;
    out.to = areas.open(folder, true, e);
    if (!out.to.fd.isValid()) return e ? e : ENOENT;
    if (isTrash(areas, out.to.path)) return EPERM;
    out.name = hiddenName();
    if (::mkdirat(out.to.fd.get(), out.name.c_str(), 0700) != 0) { e = errno; out.name.clear(); return e; }
    out.fd = UniqueFd(::openat(out.to.fd.get(), out.name.c_str(), kFolder));
    return out.fd.isValid() ? 0 : errno;
}

Outcome land(const Areas& areas, Staging& s, const std::string& as, const Hooks& hooks) {
    Job job{areas, hooks, {}, {}};
    std::vector<std::string> in;
    int e = names(s.fd.get(), in);
    if (!e && !as.empty() && !goodName(as)) e = EINVAL;
    if (e) { job.count(as, e); return job.out; }
    std::sort(in.begin(), in.end());
    if (!as.empty()) {
        (void)::fchmod(s.fd.get(), 0755);
        const int r = job.reveal(s.to.fd.get(), s.name, s.to, as);
        if (r == -1) ++job.out.skipped; else job.count(as, r);
        if (r == 0) s.name.clear();
        return job.out;
    }
    for (const auto& n : in) {
        if (job.stopped()) break;
        const int r = job.reveal(s.fd.get(), n, s.to, n);
        if (r == -1) ++job.out.skipped; else job.count(n, r);
    }
    return job.out;
}

void drop(Staging& s) {
    if (!s.name.empty() && s.to.fd.isValid()) (void)removeTree(s.to.fd.get(), s.name, s.to.dev, nullptr, nullptr);
    s.name.clear();
    s.fd = UniqueFd{};
}

Outcome copy(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks) {
    return copyOrMove(areas, items, folder, hooks, false);
}
Outcome move(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks) {
    return copyOrMove(areas, items, folder, hooks, true);
}

Outcome trash(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks) {
    Job job{areas, hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    for (const auto& path : items) {
        if (job.stopped()) break;
        const auto [parent, name] = split(path);
        job.step(name);
        int e = goodName(name) ? 0 : EINVAL;
        const Dir d = e ? Dir{} : areas.open(parent, true, e);
        job.count(name, e ? e : toTrash(areas, d, name, &job.out.changes));
    }
    return job.out;
}

Outcome erase(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks) {
    Job job{areas, hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    for (const auto& path : items) {
        if (job.stopped()) break;
        const auto [parent, name] = split(path);
        job.step(name);
        int e = goodName(name) ? 0 : EINVAL;
        const Dir d = e ? Dir{} : areas.open(parent, true, e);
        if (!e && isTrash(areas, join(d.path, name))) e = EINVAL;      // (the Trash itself: emptied, not erased)
        job.count(name, e ? e : removeTree(d.fd.get(), name, d.dev, nullptr, hooks.stop));
    }
    return job.out;
}

Outcome restore(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks) {
    Job job{areas, hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    const auto all = cans(areas);
    for (const auto& path : items) {
        if (job.stopped()) break;
        const auto [parent, name] = split(path);
        const auto can = std::find_if(all.begin(), all.end(), [&, p = parent](const TrashCan& c) { return c.path == p; });
        const std::string origin = can == all.end() || !goodName(name) ? std::string{} : originOf(*can, name);
        const auto [folder, as] = split(origin);
        job.step(as.empty() ? name : as);
        if (!goodName(as)) { job.count(name, ENOENT); continue; }
        int e = 0;
        const Dir to = openMaking(areas, folder, e);
        Dir from{UniqueFd(::dup(can->files.get())), can->path, can->top, true, can->dev};
        if (!e && isTrash(areas, to.path)) e = EINVAL;
        const int r = e ? e : job.put(from, name, to, as, true);
        if (r == -1) { ++job.out.skipped; continue; }
        if (r == 0) (void)::unlinkat(can->info.get(), (name + ".trashinfo").c_str(), 0);
        job.count(as, r);
    }
    return job.out;
}

Outcome emptyTrash(const Areas& areas, const Hooks& hooks, const std::vector<std::string>* only) {
    Job job{areas, hooks, {}, {}};
    const auto all = cans(areas);
    std::vector<std::vector<std::string>> what(all.size());
    for (size_t i = 0; i < all.size(); ++i) {
        (void)names(all[i].files.get(), what[i]);
        if (only) {
            const std::set<std::string> these(only->begin(), only->end());
            if (std::erase_if(what[i], [&](const std::string& n) { return !these.contains(join(all[i].path, n)); })) job.out.more = true;
        }
        job.progress.items += static_cast<uint32_t>(what[i].size());
    }
    for (size_t i = 0; i < all.size(); ++i) {
        const auto& can = all[i];
        for (const auto& n : what[i]) {
            if (job.stopped()) return job.out;
            job.step(n);
            const int e = removeTree(can.files.get(), n, can.dev, nullptr, hooks.stop);
            if (!e) (void)::unlinkat(can.info.get(), (n + ".trashinfo").c_str(), 0);
            job.count(n, e);
        }
        // Notes of things that aren't there any more.
        std::vector<std::string> notes;
        (void)names(can.info.get(), notes);
        struct stat st{};
        for (const auto& n : notes)
            if (n.size() > 10 && n.ends_with(".trashinfo") && !look(can.files.get(), n.substr(0, n.size() - 10), st))
                (void)::unlinkat(can.info.get(), n.c_str(), 0);
    }
    return job.out;
}

// ── Undoing ──────────────────────────────────────────────────────────────────

namespace {

// Nothing in dir/name changed after `when`. (The time a change is stamped with can't be
// set by a program, as a file's own date can.)
bool unchangedSince(int dir, const std::string& name, const timespec& when, const Hooks& hooks, bool top = true, int depth = 0) {
    struct stat st{};
    if (depth > kDeepest || (hooks.stop && hooks.stop->load()) || !look(dir, name, st)) return false;
    // (Its own last name is what it was given just before.)
    if (!top && (st.st_ctim.tv_sec > when.tv_sec || (st.st_ctim.tv_sec == when.tv_sec && st.st_ctim.tv_nsec > when.tv_nsec))) return false;
    if (!S_ISDIR(st.st_mode)) return true;
    const UniqueFd fd(::openat(dir, name.c_str(), kFolder));
    std::vector<std::string> in;
    if (!fd.isValid() || names(fd.get(), in) != 0) return false;
    return std::all_of(in.begin(), in.end(), [&](const std::string& n) { return unchangedSince(fd.get(), n, when, hooks, false, depth + 1); });
}

// 0: undone. Nothing is asked: what's in the way stays.
int undoOne(Job& job, const std::vector<TrashCan>& all, const Change& c) {
    const Areas& areas = job.areas;
    const auto [folder, name] = split(c.to);
    int e = 0;
    const Dir now = areas.open(folder, true, e);
    if (!now.fd.isValid()) return e;
    struct stat st{};
    if (!look(now.fd.get(), name, st)) return errno;
    // The very one, as it was. (A folder's own date changes with what's put in it: that
    // matters only where it would go away with it.)
    if (st.st_dev != c.dev || st.st_ino != c.ino) return ESTALE;
    if ((!S_ISDIR(st.st_mode) || c.what == Change::What::Copied) &&
        (st.st_size != c.size || st.st_mtim.tv_sec != c.mtime.tv_sec || st.st_mtim.tv_nsec != c.mtime.tv_nsec)) return ESTALE;

    switch (c.what) {
    case Change::What::Made:                                     // an empty one, or it stays
        return ::unlinkat(now.fd.get(), name.c_str(), AT_REMOVEDIR) == 0 ? 0 : errno == ENOTEMPTY || errno == EEXIST ? ESTALE : errno;
    case Change::What::Copied:
        if (!unchangedSince(now.fd.get(), name, c.when, job.hooks)) return job.stopped() ? ECANCELED : ESTALE;
        return toTrash(areas, now, name);
    case Change::What::Renamed: case Change::What::Moved: case Change::What::Trashed: break;
    }
    const auto [back, old] = split(c.from);
    const bool trashed = c.what == Change::What::Trashed;
    const auto can = std::find_if(all.begin(), all.end(), [&, p = folder](const TrashCan& t) { return t.path == p; });
    if (trashed && (can == all.end() || originOf(*can, name) != c.from)) return ENOENT;
    const Dir to = trashed ? openMaking(areas, back, e) : areas.open(back, true, e);
    if (!to.fd.isValid()) return e;
    if (isTrash(areas, to.path)) return EPERM;
    if (c.what == Change::What::Renamed) {                       // ("Photo" to "photo" again, on a FAT drive)
        struct stat there{};
        if (look(to.fd.get(), old, there) && there.st_dev == st.st_dev && there.st_ino == st.st_ino && st.st_nlink == 1)
            return ::renameat(now.fd.get(), name.c_str(), to.fd.get(), old.c_str()) == 0 ? 0 : errno;
        return renameNew(now.fd.get(), name, to.fd.get(), old);
    }
    const int r = job.put(now, name, to, old, true);
    if (r == 0 && trashed) (void)::unlinkat(can->info.get(), (name + ".trashinfo").c_str(), 0);
    return r == -1 ? EEXIST : r;
}

}  // namespace

Outcome undo(const Areas& areas, std::vector<Change>& changes, const Hooks& hooks) {
    Hooks quiet = hooks;
    quiet.ask = nullptr;
    Job job{areas, quiet, {}, {}};
    job.progress.items = static_cast<uint32_t>(std::count_if(changes.begin(), changes.end(), [](const Change& c) { return !c.aside; }));
    const auto all = cans(areas);
    std::vector<Change> left;
    for (size_t i = changes.size(); i-- > 0;) {
        Change& c = changes[i];
        if (job.stopped()) { left.push_back(std::move(c)); continue; }
        const std::string name = split(c.from.empty() ? c.to : c.from).second;
        // What made room goes back only after the one that took it.
        const bool waits = c.aside && !left.empty() && left.back().to == c.from;
        if (!c.aside) job.step(name);
        const int e = waits ? 0 : undoOne(job, all, c);
        if (waits || e) left.push_back(c);
        if (!waits && (e || !c.aside)) job.count(name, e);
    }
    std::reverse(left.begin(), left.end());
    changes = std::move(left);
    job.out.changes.clear();
    return job.out;
}

// ── In words ─────────────────────────────────────────────────────────────────

std::string errorText(int e) {
    switch (e) {
        case 0:            return "Done.";
        case ENOENT:       return "It isn't there any more.";
        case EACCES:
        case EPERM:        return "You aren't allowed to do that there.";
        case EROFS:        return "It can only be read there, not changed.";
        case EEXIST:       return "That name is taken.";
        case ENAMETOOLONG: return "That name is too long.";
        case ENOSPC:
        case EDQUOT:       return "There isn't enough room.";
        case EFBIG:        return "It's too big for that drive.";
        case EINVAL:       return "It can't go there.";
        case EFTYPE:       return "It isn't an ordinary file.";
        case EILSEQ:       return "A name there can't have any of these in it: \\ : * ? \" < > |";   // (a share)
        case EOPNOTSUPP:   return "That drive can't hold it.";
        case ESTALE:       return "It changed while it was being moved, so it was left where it was.";
        case ENOTEMPTY:    return "Something in it changed meanwhile, and was left where it was.";
        case EBUSY:        return "It's in use.";
        case ENXIO:        return "It isn't available now. If it's a phone, unlock it and check it's set to File transfer.";   // (media_ops)
        case EXDEV:        return "That can't be done between two of these. Copy it here first.";
        case ENOTCONN:     return "The connection to that computer was lost. Open the folder again, at the left in Files.";   // (a share)
        case EIO:          return "It stopped answering. Check the cable, then try again.";
        default:           return std::string(std::strerror(e)) + ".";
    }
}

std::string sayUndone(Change::What what, const Outcome& o) {
    const bool one = o.done == 1;
    const std::string n = std::to_string(o.done) + (one ? " item " : " items ");
    std::string s;
    if (o.done) switch (what) {
        case Change::What::Renamed: s = "Undone: it has its old name again."; break;
        case Change::What::Made:    s = "Undone: the new folder is gone."; break;
        case Change::What::Copied:  s = std::string("Undone: ") + (one ? "the copy is" : std::to_string(o.done) + " copies are") + " in the Trash."; break;
        case Change::What::Moved:   s = "Undone: " + n + "moved back."; break;
        case Change::What::Trashed: s = "Undone: " + n + "put back."; break;
    }
    if (o.failed) {
        const std::string why = o.error == ESTALE ? "It has changed since." : o.error == EEXIST ? "Something else has that name now." : errorText(o.error);
        s += std::string(s.empty() ? "" : " ") +
             (o.failed == 1 ? "“" + shorter(o.failed_name, 80) + "” stays as it is. " : std::to_string(o.failed) + " items stay as they are. “" + shorter(o.failed_name, 60) + "”: ") + why;
    }
    if (o.stopped) s += std::string(s.empty() ? "" : " ") + "Stopped.";
    return s.empty() ? "There's nothing to undo." : s;
}

std::string say(Verb verb, const Outcome& o) {
    static const char* kDone[] = {"", "copied", "moved", "moved to the Trash", "put back", "deleted"};
    const char* done = kDone[verb == Verb::Erase ? 5 : std::clamp(static_cast<int>(verb), 1, 5)];
    auto items = [](uint32_t n) { return std::to_string(n) + (n == 1 ? " item " : " items "); };
    std::string s;
    if (o.failed == 1) {
        s = "“" + shorter(o.failed_name, 80) + "” couldn't be " + done + ". " + errorText(o.error);
    } else if (o.failed > 1) {
        s = items(o.failed) + "couldn't be " + done + ". “" + shorter(o.failed_name, 60) + "”: " + errorText(o.error);
    }
    if (o.stopped) s += std::string(s.empty() ? "" : " ") + "Stopped.";
    if (o.done || s.empty()) s = items(o.done) + done + "." + (s.empty() ? "" : " " + s);
    if (verb == Verb::Empty && !o.failed && !o.stopped && !o.more) s = "The Trash is empty.";
    return s;
}

}  // namespace fbx::xserver::fileops
