#include "xserver/archive_ops.h"

#include "xserver/archive_stream.h"
#include "xserver/peer_identity.h"
#include "xserver/spawn_util.h"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <cerrno>
#include <csignal>
#include <dirent.h>
#include <cstring>
#include <fcntl.h>
#include <locale.h>
#include <memory>
#include <poll.h>
#include <set>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fbx::xserver::archiveops {

using archive::Kind;
using archive::Piece;
using archive::Record;
using archive::Trouble;
using fileops::Areas;
using fileops::Dir;
using fileops::Hooks;
using fileops::Outcome;

namespace {

constexpr size_t kMostEntries = 200000, kDeepest = 100;

std::string g_reader;
std::string reader() {
    if (!g_reader.empty()) return g_reader;
    return spawn::firstExecutable({peer::ownDirectory() + "xarchive", "/usr/local/bin/xarchive"});
}

std::pair<std::string, std::string> split(const std::string& path) {
    const size_t at = path.rfind('/');
    if (at == std::string::npos) return {{}, path};
    return {at == 0 ? "/" : path.substr(0, at), path.substr(at + 1)};
}

int errnoOf(Trouble t) {
    switch (t) {
        case Trouble::NeedsPassword: return ENEEDAUTH;
        case Trouble::WrongPassword: return EAUTH;
        case Trouble::NotAnArchive:  return EFTYPE;
        default:                     return EBADMSG;
    }
}

// "a/b/c" in its parts; none if a name in it couldn't be a file's.
std::vector<std::string> parts(const std::string& path) {
    std::vector<std::string> out;
    for (size_t at = 0; at <= path.size();) {
        size_t end = path.find('/', at);
        if (end == std::string::npos) end = path.size();
        out.push_back(path.substr(at, end - at));
        if (!fileops::goodName(out.back()) || out.size() > kDeepest) return {};
        at = end + 1;
    }
    return out;
}

// xarchive at work on one file. What it says is read here; ended, it's gone.
class Reading {
public:
    int start(const Areas& areas, const std::string& path, const char* how, const std::string& password, const std::vector<std::string>& wanted) {
        const auto [folder, name] = split(path);
        if (!fileops::goodName(name)) return EINVAL;
        int e = 0;
        const Dir d = areas.open(folder, false, e);
        if (!d.fd.isValid()) return e;
        // (Not waiting for a pipe somebody calls .zip.)
        UniqueFd file(::openat(d.fd.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st{};
        if (!file.isValid() || ::fstat(file.get(), &st) != 0) return errno;
        if (!S_ISREG(st.st_mode)) return EFTYPE;
        size_ = static_cast<uint64_t>(st.st_size);

        UniqueFd words(::memfd_create("archive", MFD_CLOEXEC));
        std::string said(password.c_str(), password.size() + 1);
        for (const auto& w : wanted) said.append(w.c_str(), w.size() + 1);
        if (!words.isValid() || ::pwrite(words.get(), said.data(), said.size(), 0) != static_cast<ssize_t>(said.size())) return ENOMEM;
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) return errno;
        UniqueFd from(p[0]), to(p[1]);
        // Past the numbers they get there, so that none is written over.
        const auto high = [](const UniqueFd& fd) { return UniqueFd(::fcntl(fd.get(), F_DUPFD_CLOEXEC, 10)); };
        const UniqueFd a = high(file), b = high(to), c = high(words);
        if (!a.isValid() || !b.isValid() || !c.isValid()) return EMFILE;
        spawn::Options o;
        o.stdin_fd = a.get();
        o.stdout_fd = b.get();
        o.third_fd = c.get();
        pid_ = spawn::start(reader(), "xarchive", {how}, o);
        if (pid_ < 0) return ENOENT;
        pipe_ = std::move(from);
        return 0;
    }
    ~Reading() {
        pipe_ = UniqueFd{};
        // (The desktop reaps its children also elsewhere: only one that's still there is this one.)
        if (pid_ <= 0 || ::waitpid(pid_, nullptr, WNOHANG) != 0) return;
        ::kill(pid_, SIGKILL);
        while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
    [[nodiscard]] uint64_t size() const { return size_; }

    // All of it, or an errno: EBADMSG if it ends before.
    int get(void* to, size_t n, const std::atomic<bool>* stop) {
        for (char* at = static_cast<char*>(to); n > 0;) {
            if (stop && stop->load()) return ECANCELED;
            pollfd p{pipe_.get(), POLLIN, 0};
            const int ready = ::poll(&p, 1, 200);
            if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
            const ssize_t got = ::read(pipe_.get(), at, n);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return EBADMSG;
            at += got;
            n -= static_cast<size_t>(got);
        }
        return 0;
    }
    // The next entry; `end` at the end.
    int next(Record& r, std::string& name, std::string& link, bool& end, const std::atomic<bool>* stop) {
        if (const int e = get(&r, sizeof(r), stop)) return e;
        if (r.magic != Record{}.magic || r.name > archive::kMostName || r.link > archive::kMostName) return EBADMSG;
        if (r.kind == Kind::Failed) return errnoOf(r.trouble);
        end = r.kind == Kind::End;
        name.resize(r.name);
        link.resize(r.link);
        if (const int e = get(name.data(), name.size(), stop)) return e;
        return get(link.data(), link.size(), stop);
    }

private:
    UniqueFd pipe_;
    pid_t pid_ = -1;
    uint64_t size_ = 0;
};

// The folder `to` names beneath `root`, made if it isn't there. Links in it aren't followed.
int walk(int root, const std::vector<std::string>& to, size_t n, UniqueFd& out) {
    UniqueFd at(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (size_t i = 0; i < n && at.isValid(); ++i) {
        if (::mkdirat(at.get(), to[i].c_str(), 0755) != 0 && errno != EEXIST) return errno;
        at = UniqueFd(::openat(at.get(), to[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    }
    if (!at.isValid()) return errno;
    out = std::move(at);
    return 0;
}

// Where a link in the folder `at` deep leads: still inside?
bool staysInside(const std::string& link, size_t depth) {
    if (link.empty() || link.front() == '/') return false;
    size_t deep = depth;
    for (size_t at = 0; at <= link.size();) {
        size_t end = link.find('/', at);
        if (end == std::string::npos) end = link.size();
        const std::string part = link.substr(at, end - at);
        if (part == "..") { if (deep-- == 0) return false; }
        else if (!part.empty() && part != ".") ++deep;
        at = end + 1;
    }
    return true;
}

int writeAll(int fd, const char* p, size_t n) {
    while (n > 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return w < 0 ? errno : EIO;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return 0;
}

}  // namespace

void setReader(std::string path) { g_reader = std::move(path); }

int list(const Areas& areas, const std::string& path, const std::string& password, std::vector<Entry>& out) {
    Reading in;
    if (const int e = in.start(areas, path, "list", password, {})) return e;
    Record r;
    std::string name, link;
    std::set<std::string> folders;
    for (bool end = false;;) {
        if (const int e = in.next(r, name, link, end, nullptr)) return e;
        if (end) return 0;
        const auto p = parts(name);
        if (p.empty()) continue;
        if (out.size() >= kMostEntries) return EFBIG;
        // (Many don't say which folders there are.)
        std::string at;
        for (size_t i = 0; i + 1 < p.size(); ++i) {
            at += (at.empty() ? "" : "/") + p[i];
            if (folders.insert(at).second) out.push_back({at, fileops::Kind::Folder, false, false, 0, r.mtime});
        }
        if (r.kind == Kind::Folder && !folders.insert(name).second) continue;
        out.push_back({name, r.kind == Kind::Folder ? fileops::Kind::Folder : r.kind == Kind::Other ? fileops::Kind::Other : fileops::Kind::File,
                       r.kind == Kind::Link, r.encrypted != 0, std::max<int64_t>(0, r.size), r.mtime});
    }
}

Outcome unpack(const Areas& areas, const std::string& path, const std::string& folder, const std::string& password,
               const std::vector<std::string>& wanted, const Hooks& hooks) {
    Outcome out;
    const std::string label = split(path).second;
    const auto failed = [&](int e) {
        if (e == ECANCELED) out.stopped = true;
        else if (out.failed++ == 0) { out.failed_name = label; out.error = e; }
        return out;
    };
    fileops::Staging s;
    struct Clean { fileops::Staging& s; ~Clean() { fileops::drop(s); } } clean{s};
    if (const int e = fileops::stage(areas, folder, s)) return failed(e);
    Reading in;
    if (const int e = in.start(areas, path, "read", password, wanted)) return failed(e);

    fileops::Progress at;
    at.total = in.size();
    Record r;
    std::string name, link;
    std::vector<char> piece(archive::kMostPiece);
    std::set<std::string> tops;
    struct Late { std::vector<std::string> folder; int64_t mtime; };
    std::vector<Late> late;                                  // (a folder's date changes with what's put in it)
    uint32_t odd = 0;
    int odd_error = 0;
    std::string odd_name;
    const auto left = [&](const std::string& what, int e) { if (odd++ == 0) { odd_name = what; odd_error = e; } };

    for (bool end = false;;) {
        if (const int e = in.next(r, name, link, end, hooks.stop)) return failed(e);
        if (end) break;
        // Chosen ones go by their own names, without the folders they were in.
        std::string as = name;
        if (!wanted.empty()) {
            const auto w = std::find_if(wanted.begin(), wanted.end(), [&](const std::string& x) { return name == x || name.starts_with(x + "/"); });
            if (w == wanted.end()) return failed(EBADMSG);
            as = name.substr(split(*w).first.empty() ? 0 : split(*w).first.size() + 1);
        }
        const auto p = parts(as);
        at.name = split(name).second;
        ++at.item;
        if (hooks.progress) hooks.progress(at);
        UniqueFd dir, file;
        int e = p.empty() ? EINVAL : walk(s.fd.get(), p, r.kind == Kind::Folder ? p.size() : p.size() - 1, dir);
        if (e == ENOSPC || e == EDQUOT) return failed(e);
        if (!e) tops.insert(p.front());
        const std::string last = p.empty() ? std::string{} : p.back();
        if (!e && r.kind != Kind::Folder) (void)::unlinkat(dir.get(), last.c_str(), 0);       // (it's in there twice: the later one counts)
        if (!e && r.kind == Kind::Folder) late.push_back({p, r.mtime});
        if (!e && r.kind == Kind::Other) e = EFTYPE;
        if (!e && r.kind == Kind::Link) e = !staysInside(link, p.size() - 1) ? EINVAL : ::symlinkat(link.c_str(), dir.get(), last.c_str()) == 0 ? 0 : errno;
        if (!e && r.kind == Kind::HardLink) {
            std::string to = link;
            if (!wanted.empty())
                for (const auto& w : wanted)
                    if (link == w || link.starts_with(w + "/")) to = link.substr(split(w).first.empty() ? 0 : split(w).first.size() + 1);
            const auto q = parts(to);
            UniqueFd from;
            struct stat st{};
            e = q.empty() ? EINVAL : walk(s.fd.get(), q, q.size() - 1, from);
            if (!e && (::fstatat(from.get(), q.back().c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))) e = ENOENT;
            if (!e && ::linkat(from.get(), q.back().c_str(), dir.get(), last.c_str(), 0) != 0) e = errno;
        }
        if (r.kind == Kind::File) {
            if (!e) {
                file = UniqueFd(::openat(dir.get(), last.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
                if (!file.isValid()) e = errno;
            }
            for (Piece x;;) {                                // (read in any case: the next entry is after it)
                if (const int bad = in.get(&x, sizeof(x), hooks.stop)) return failed(bad);
                if (x.bytes == UINT32_MAX) return failed(errnoOf(static_cast<Trouble>(x.pad)));
                if (x.bytes > archive::kMostPiece) return failed(EBADMSG);
                if (x.bytes == 0) break;
                if (const int bad = in.get(piece.data(), x.bytes, hooks.stop)) return failed(bad);
                at.bytes = std::min(x.at, at.total);
                if (hooks.progress) hooks.progress(at);
                if (!e) e = writeAll(file.get(), piece.data(), x.bytes);
                if (e == ENOSPC || e == EDQUOT) return failed(e);
            }
            if (!e) {
                (void)::fchmod(file.get(), (r.mode & 0777) | 0600);
                if (r.mtime > 0) { const timespec t[2] = {{r.mtime, 0}, {r.mtime, 0}}; (void)::futimens(file.get(), t); }
            }
        }
        if (e) left(name, e);
    }
    for (size_t i = late.size(); i-- > 0;) {
        UniqueFd d;
        if (late[i].mtime <= 0 || walk(s.fd.get(), late[i].folder, late[i].folder.size(), d) != 0) continue;
        const timespec t[2] = {{late[i].mtime, 0}, {late[i].mtime, 0}};
        (void)::futimens(d.get(), t);
    }
    if (tops.empty() && !odd) return failed(wanted.empty() ? ENOENT : EBADMSG);
    if (!tops.empty()) out = fileops::land(areas, s, wanted.empty() && tops.size() > 1 ? baseOf(label) : std::string{}, hooks);
    if (odd) { if (out.failed == 0) { out.failed_name = odd_name; out.error = odd_error; } out.failed += odd; }
    return out;
}

// ── Making one ──────────────────────────────────────────────────────────────

namespace {


constexpr struct { const char* end; bool zip; int filter; } kEndings[] = {
    {".zip", true, ARCHIVE_FILTER_NONE}, {".tar", false, ARCHIVE_FILTER_NONE},
    {".tar.gz", false, ARCHIVE_FILTER_GZIP}, {".tgz", false, ARCHIVE_FILTER_GZIP},
    {".tar.xz", false, ARCHIVE_FILTER_XZ}, {".txz", false, ARCHIVE_FILTER_XZ},
    {".tar.zst", false, ARCHIVE_FILTER_ZSTD}, {".tar.bz2", false, ARCHIVE_FILTER_BZIP2}, {".tbz2", false, ARCHIVE_FILTER_BZIP2},
};

bool endsWith(std::string s, const std::string& end) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return s.size() > end.size() && s.ends_with(end);
}

struct Packing {
    struct archive* a = nullptr;
    const Hooks& hooks;
    fileops::Progress at{};
    dev_t dev = 0;                                           // itself, hidden
    ino_t ino = 0;
    uint32_t left = 0;
    int left_error = 0, error = 0;
    std::string left_name{};
    std::vector<char> buf = std::vector<char>(1u << 18);

    [[nodiscard]] bool over() { return error || (hooks.stop && hooks.stop->load()); }
    void leave(const std::string& name, int e) { if (left++ == 0) { left_name = name; left_error = e; } }

    // dir/name as `path`; only counted, with `count`.
    void add(int dir, const std::string& name, const std::string& path, bool count, size_t depth) {
        struct stat st{};
        if (over()) return;
        if (::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) { if (!count) leave(path, errno); return; }
        if (st.st_dev == dev && st.st_ino == ino) return;
        if (count) {
            if (S_ISREG(st.st_mode)) at.total += static_cast<uint64_t>(st.st_size);
        } else if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
            return leave(path, EFTYPE);
        }
        UniqueFd fd;
        if (!S_ISLNK(st.st_mode) && (!count || S_ISDIR(st.st_mode))) {
            fd = UniqueFd(::openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (S_ISDIR(st.st_mode) ? O_DIRECTORY : 0)));
            if (!fd.isValid()) { if (!count) leave(path, errno); return; }
        }
        if (!count) {
            at.name = name;
            if (hooks.progress) hooks.progress(at);
            if (const int e = write(fd.get(), dir, name, path, st)) { if (!error) leave(path, e); return; }
        }
        if (!S_ISDIR(st.st_mode)) return;
        if (depth > kDeepest) { if (!count) leave(path, ELOOP); return; }
        std::vector<std::string> in;
        if (DIR* d = ::fdopendir(::fcntl(fd.get(), F_DUPFD_CLOEXEC, 0))) {
            while (const dirent* e = ::readdir(d))
                if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) in.emplace_back(e->d_name);
            ::closedir(d);
        }
        std::sort(in.begin(), in.end());
        for (const auto& n : in) add(fd.get(), n, path + "/" + n, count, depth + 1);
    }

    int write(int fd, int dir, const std::string& name, const std::string& path, const struct stat& st) {
        struct Free { void operator()(archive_entry* e) const { archive_entry_free(e); } };
        const std::unique_ptr<archive_entry, Free> e(archive_entry_new());
        archive_entry_update_pathname_utf8(e.get(), path.c_str());
        archive_entry_set_pathname(e.get(), path.c_str());
        archive_entry_set_filetype(e.get(), st.st_mode & S_IFMT);
        archive_entry_set_perm(e.get(), st.st_mode & 0777);  // (not whose: that's nobody else's to know)
        archive_entry_set_mtime(e.get(), st.st_mtim.tv_sec, 0);
        if (S_ISREG(st.st_mode)) archive_entry_set_size(e.get(), st.st_size);
        if (S_ISLNK(st.st_mode)) {
            const ssize_t n = ::readlinkat(dir, name.c_str(), buf.data(), 4096);
            if (n <= 0 || n >= 4096) return n < 0 ? errno : ENAMETOOLONG;
            archive_entry_set_symlink(e.get(), std::string(buf.data(), static_cast<size_t>(n)).c_str());
        }
        const int rc = archive_write_header(a, e.get());
        if (rc == ARCHIVE_FATAL) return error = archive_errno(a) ? archive_errno(a) : EIO;
        if (rc < ARCHIVE_WARN) return archive_errno(a) ? archive_errno(a) : EINVAL;
        if (!S_ISREG(st.st_mode)) return 0;
        // As large as it said, whatever it does meanwhile: filled up, or cut.
        int bad = 0;
        for (off_t togo = st.st_size; togo > 0;) {
            if (hooks.stop && hooks.stop->load()) return 0;
            const size_t some = static_cast<size_t>(std::min<off_t>(togo, static_cast<off_t>(buf.size())));
            ssize_t n = bad ? 0 : ::read(fd, buf.data(), some);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { if (!bad) bad = n < 0 ? errno : ESTALE; std::fill_n(buf.begin(), some, '\0'); n = static_cast<ssize_t>(some); }
            if (archive_write_data(a, buf.data(), static_cast<size_t>(n)) < 0) return error = archive_errno(a) ? archive_errno(a) : EIO;
            togo -= n;
            at.bytes += static_cast<uint64_t>(n);
            if (hooks.progress) hooks.progress(at);
        }
        return bad;
    }
};

}  // namespace

std::string baseOf(const std::string& name) {
    static const char* kMore[] = {".7z", ".rar", ".tar.lz4", ".tar.lzma", ".cpio", ".iso", ".jar", ".xpi", ".cab", ".pkg", ".gz", ".xz", ".bz2", ".zst"};
    size_t cut = 0;
    for (const auto& e : kEndings) if (endsWith(name, e.end)) cut = std::max(cut, std::strlen(e.end));
    for (const char* e : kMore) if (!cut && endsWith(name, e)) cut = std::strlen(e);
    const std::string base = name.substr(0, name.size() - cut);
    return cut && fileops::goodName(base) ? base : name + " files";
}

bool canPack(const std::string& name) {
    return std::any_of(std::begin(kEndings), std::end(kEndings), [&](const auto& e) { return endsWith(name, e.end); });
}

Outcome pack(const Areas& areas, const std::string& path, const std::vector<std::string>& items, const Hooks& hooks) {
    Outcome out;
    const auto [folder, name] = split(path);
    const auto failed = [&](const std::string& what, int e) {
        if (out.failed++ == 0) { out.failed_name = what; out.error = e; }
        return out;
    };
    if (!fileops::goodName(name) || !canPack(name) || items.empty()) return failed(name, EINVAL);
    fileops::Staging s;
    struct Clean { fileops::Staging& s; ~Clean() { fileops::drop(s); } } clean{s};
    if (const int e = fileops::stage(areas, folder, s)) return failed(name, e);
    UniqueFd file(::openat(s.fd.get(), name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644));
    struct stat st{};
    if (!file.isValid() || ::fstat(s.fd.get(), &st) != 0) return failed(name, errno);

    // (libarchive writes names as this thread's locale has them.)
    struct Utf8 {
        locale_t now = ::newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr), was = now ? ::uselocale(now) : nullptr;
        ~Utf8() { if (now) { (void)::uselocale(was); ::freelocale(now); } }
    } utf8;
    struct Free { void operator()(struct archive* a) const { archive_write_free(a); } };
    const std::unique_ptr<struct archive, Free> a(archive_write_new());
    size_t longest = 0;
    for (const auto& e : kEndings) {
        if (!endsWith(name, e.end) || std::strlen(e.end) < longest) continue;
        longest = std::strlen(e.end);
        if (e.zip) { archive_write_set_format_zip(a.get()); (void)archive_write_set_options(a.get(), "zip:hdrcharset=UTF-8"); }
        else archive_write_set_format_pax_restricted(a.get());
        (void)archive_write_add_filter(a.get(), e.filter);
        break;
    }
    if (archive_write_open_fd(a.get(), file.get()) != ARCHIVE_OK) return failed(name, EIO);

    // (The hidden folder it's made in may be in what's packed.)
    Packing p{a.get(), hooks, {}, st.st_dev, st.st_ino};
    p.at.items = static_cast<uint32_t>(items.size());
    for (const bool count : {true, false}) {
        for (const auto& item : items) {
            const auto [parent, n] = split(item);
            int e = fileops::goodName(n) ? 0 : EINVAL;
            const Dir d = e ? Dir{} : areas.open(parent, false, e);
            if (!count) ++p.at.item;
            if (e) { if (!count) p.leave(n, e); continue; }
            p.add(d.fd.get(), n, n, count, 0);
        }
    }
    if (hooks.stop && hooks.stop->load()) { out.stopped = true; return out; }
    if (p.error) return failed(name, p.error);
    if (p.left && p.at.bytes == 0 && p.left >= items.size()) return failed(p.left_name, p.left_error);
    if (archive_write_close(a.get()) != ARCHIVE_OK || ::fsync(file.get()) != 0) return failed(name, archive_errno(a.get()) ? archive_errno(a.get()) : errno ? errno : EIO);
    out = fileops::land(areas, s, {}, hooks);
    if (p.left) { if (out.failed == 0) { out.failed_name = p.left_name; out.error = p.left_error; } out.failed += p.left; }
    return out;
}

// ── In words ────────────────────────────────────────────────────────────────

std::string errorText(int e) {
    switch (e) {
        case ENEEDAUTH: return "It needs a password.";
        case EAUTH:     return "That isn't its password.";
        case EBADMSG:   return "The archive is damaged.";
        case EFTYPE:    return "It isn't an archive that can be opened here.";
        case EFBIG:     return "There are too many files in it to show.";
        default:        return fileops::errorText(e);
    }
}

std::string say(bool packing, const Outcome& o) {
    std::string name = o.failed_name;
    if (name.size() > 70) { size_t n = 67; while (n > 0 && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n; name = name.substr(0, n) + "…"; }
    if (!o.done) {
        if (o.stopped) return "Stopped. Nothing was " + std::string(packing ? "packed." : "extracted.");
        if (o.failed) return "“" + name + "” couldn't be " + (packing ? "packed. " : "extracted. ") + errorText(o.error);
        return o.skipped ? "Nothing was replaced." : "Done.";
    }
    std::string s = packing ? "Packed." : o.done == 1 ? "Extracted." : "Extracted " + std::to_string(o.done) + " items.";
    if (o.failed) {
        const char* why = o.error == EFTYPE ? "It isn't an ordinary file." : o.error == EINVAL ? "It would lead out of the folder." : nullptr;
        s += (o.failed == 1 ? " “" + name + "” was left out. " : " " + std::to_string(o.failed) + " files were left out, “" + name + "” first. ") + (why ? why : errorText(o.error));
    }
    if (o.stopped) s += " Stopped.";
    return s;
}

}  // namespace fbx::xserver::archiveops
