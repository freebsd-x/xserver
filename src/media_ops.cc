// Phones and cameras in Files (media_ops.h): a path in one goes to its xmtp.

#include "xserver/media_ops.h"

#include "xserver/mtp_wire.h"
#include "xserver/peer_identity.h"
#include "xserver/share_names.h"
#include "xserver/spawn_util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fbx::xserver::mediaops {

using fileops::Areas;
using fileops::Hooks;
using fileops::Outcome;
using mtpwire::Op;
using mtpwire::What;

namespace {

std::string g_program;
std::string program() {
    if (!g_program.empty()) return g_program;
    if (const char* e = std::getenv("XMTP"); e && *e) return e;
    return spawn::firstExecutable({peer::ownDirectory() + "xmtp", "/usr/local/bin/xmtp"});
}
std::string g_share_program;
std::string shareProgram() {
    if (!g_share_program.empty()) return g_share_program;
    if (const char* e = std::getenv("XSMB"); e && *e) return e;
    return spawn::firstExecutable({peer::ownDirectory() + "xsmb", "/usr/local/bin/xsmb"});
}

// One that's open: its xmtp, and the socket to it. One ask at a time.
struct Device {
    std::string root;
    pid_t pid = -1;
    UniqueFd sock;
    std::mutex mu;
    std::atomic<bool> broken{false};
    bool share = false;                                          // another computer's (xsmb), not a phone

    ~Device() {
        sock = UniqueFd{};                                       // (it ends when nobody's asking)
        if (pid <= 0) return;
        for (int i = 0; i < 20 && ::waitpid(pid, nullptr, WNOHANG) == 0; ++i) ::usleep(50000);
        if (::waitpid(pid, nullptr, WNOHANG) == 0) { ::kill(pid, SIGKILL); while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {} }
    }
    // It doesn't answer any more: a cable, or the network.
    [[nodiscard]] int gone() const { return share ? ENOTCONN : EIO; }
    bool ask(Op op, const std::vector<std::string>& words, uint64_t size = 0) {
        std::string body = mtpwire::strings(words);
        mtpwire::Ask a;
        a.op = op;
        a.size = size;
        a.len = static_cast<uint32_t>(body.size());
        const bool sent = mtpwire::putAll(sock.get(), &a, sizeof(a)) && mtpwire::putAll(sock.get(), body.data(), body.size());
        if (op == Op::SignIn) ::explicit_bzero(body.data(), body.size());
        if (!sent) broken = true;
        return sent;
    }
    // The reply to an ask: its rc (gone() if its helper has).
    int reply(mtpwire::Said& s, std::vector<uint8_t>& body) {
        if (broken || !mtpwire::hear(sock.get(), s, body)) { broken = true; return gone(); }
        if (share && s.rc == ENOTCONN) broken = true;             // (xsmb can't connect again: another one can)
        return s.rc;
    }
    int simple(Op op, const std::vector<std::string>& words, uint64_t* size = nullptr, std::vector<uint8_t>* out = nullptr, uint64_t with = 0) {
        if (broken) return gone();
        if (!ask(op, words, with)) return gone();
        mtpwire::Said s;
        std::vector<uint8_t> body;
        const int e = reply(s, body);
        if (size) *size = s.size;
        if (out) *out = std::move(body);
        return e;
    }
};

std::mutex g_mu;
std::map<std::string, std::shared_ptr<Device>> g_open;

// The one a path is in, and the path on it.
std::shared_ptr<Device> deviceOf(const std::string& path, std::string& on) {
    std::lock_guard lk(g_mu);
    for (const auto& [root, d] : g_open) {
        if (path == root) { on.clear(); return d; }
        if (path.size() > root.size() + 1 && path.starts_with(root) && path[root.size()] == '/') {
            on = path.substr(root.size() + 1);
            // Each part a name ("..", "", "." aren't): nothing here goes anywhere but where it says.
            for (size_t at = 0; at <= on.size();) {
                size_t end = on.find('/', at);
                if (end == std::string::npos) end = on.size();
                if (!fileops::goodName(on.substr(at, end - at))) return nullptr;
                at = end + 1;
            }
            return d;
        }
    }
    return nullptr;
}

std::pair<std::string, std::string> split(const std::string& path) {
    const size_t at = path.rfind('/');
    if (at == std::string::npos) return {{}, path};
    return {at == 0 ? "/" : path.substr(0, at), path.substr(at + 1)};
}

struct Listed { std::string name; bool folder = false; uint64_t size = 0; int64_t mtime = 0; };
int listOn(Device& d, const std::string& on, std::vector<Listed>& out) {
    std::lock_guard lk(d.mu);
    uint64_t count = 0;
    std::vector<uint8_t> body;
    if (const int e = d.simple(Op::List, {on}, &count, &body)) return e;
    out.clear();
    for (size_t at = 0; at < body.size() && out.size() < count;) {
        if (body.size() - at < sizeof(mtpwire::Entry)) return EBADMSG;
        mtpwire::Entry r;
        std::memcpy(&r, body.data() + at, sizeof(r));
        at += sizeof(r);
        const auto end = std::find(body.begin() + static_cast<ptrdiff_t>(at), body.end(), 0);
        if (end == body.end()) return EBADMSG;
        std::string name(body.begin() + static_cast<ptrdiff_t>(at), end);
        at = static_cast<size_t>(end - body.begin()) + 1;
        if (!fileops::goodName(name)) continue;                  // (xmtp makes them good: one that isn't is skipped)
        out.push_back({std::move(name), r.folder != 0, r.size, r.mtime});
    }
    return 0;
}

// A file of the device's, to `fd`; `each` told how much came. Stopped: ECANCELED.
int getOn(Device& d, const std::string& on, int fd, const std::function<void(size_t)>& each, const std::atomic<bool>* stop,
          size_t most = 0, std::string* into = nullptr) {
    std::lock_guard lk(d.mu);
    if (d.broken || !d.ask(Op::Get, {on})) return d.gone();
    mtpwire::Said s;
    std::vector<uint8_t> body;
    if (const int e = d.reply(s, body)) return e;
    int trouble = 0;
    uint64_t got = 0;
    for (;;) {
        if (!mtpwire::hear(d.sock.get(), s, body, mtpwire::kChunk)) { d.broken = true; return d.gone(); }
        if (s.what == What::End) { if (d.share && s.rc == ENOTCONN) d.broken = true; return trouble ? trouble : s.rc; }
        if (s.what != What::Data) { d.broken = true; return EBADMSG; }
        if (trouble) continue;                                   // (the rest comes anyway: let go)
        got += body.size();
        if (stop && stop->load()) { trouble = ECANCELED; continue; }
        if (most && got > most) { trouble = EFBIG; continue; }
        if (into) into->append(body.begin(), body.end());
        for (size_t at = 0; fd >= 0 && at < body.size();) {
            const ssize_t w = ::write(fd, body.data() + at, body.size() - at);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { trouble = w < 0 ? errno : EIO; break; }
            at += static_cast<size_t>(w);
        }
        if (each) each(body.size());
    }
}

// `fd`'s `size` bytes, as a new file on the device.
int putOn(Device& d, const std::string& folder, const std::string& name, int fd, uint64_t size,
          const std::function<void(size_t)>& each, const std::atomic<bool>* stop) {
    std::lock_guard lk(d.mu);
    if (d.broken || !d.ask(Op::Put, {folder, name}, size)) return d.gone();
    std::vector<uint8_t> chunk(mtpwire::kChunk);
    int trouble = 0;
    for (uint64_t left = size; left > 0;) {
        if (stop && stop->load()) { trouble = ECANCELED; break; }
        const ssize_t r = ::read(fd, chunk.data(), static_cast<size_t>(std::min<uint64_t>(left, chunk.size())));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { trouble = r < 0 ? errno : EIO; break; }    // (it got shorter while being copied)
        if (!mtpwire::say(d.sock.get(), What::Data, 0, 0, chunk.data(), static_cast<size_t>(r))) { d.broken = true; return d.gone(); }
        left -= static_cast<uint64_t>(r);
        if (each) each(static_cast<size_t>(r));
    }
    if (trouble && !mtpwire::say(d.sock.get(), What::End, trouble)) { d.broken = true; return d.gone(); }
    mtpwire::Said s;
    std::vector<uint8_t> body;
    const int e = d.reply(s, body);
    return trouble ? trouble : e;
}

int simpleOn(Device& d, Op op, const std::vector<std::string>& words, uint64_t* size = nullptr) {
    std::lock_guard lk(d.mu);
    return d.simple(op, words, size);
}

// ── A job's bookkeeping, as file_ops keeps it ───────────────────────────────

struct Job {
    const Hooks& hooks;
    Outcome out;
    fileops::Progress progress;
    bool stopped() {
        if (hooks.stop && hooks.stop->load()) out.stopped = true;
        return out.stopped;
    }
    void step(const std::string& name) {
        ++progress.item;
        progress.name = name;
        if (hooks.progress) hooks.progress(progress);
    }
    void moved(size_t n) {
        progress.bytes += n;
        if (hooks.progress) hooks.progress(progress);
    }
    void count(const std::string& name, int e) {
        if (e == 0) { ++out.done; return; }
        if (e == ECANCELED) { out.stopped = true; return; }
        if (out.failed++ == 0) { out.failed_name = name; out.error = e; }
    }
};

// What's in a folder of the device's, all the way down: its files' sizes, for progress.
uint64_t sizeOn(Device& d, const std::string& on, bool folder, uint64_t size, int depth = 0) {
    if (!folder) return size;
    std::vector<Listed> in;
    if (depth > 64 || listOn(d, on, in) != 0) return 0;
    uint64_t total = 0;
    for (const auto& i : in) total += sizeOn(d, on + "/" + i.name, i.folder, i.size, depth + 1);
    return total;
}

// The files that came, by their path on the device, as they were listed: what a move may
// delete there.
using Came = std::map<std::string, Listed>;

// From the device into `at` (an open folder), as `name`: a file, or a folder and what's in it.
// With `came` it's all on the disk after, and as long as the device said.
int download(Device& d, const std::string& on, const Listed& what, int at, const std::string& name, Job& job, Came* came = nullptr, int depth = 0) {
    const bool folder = what.folder;
    if (job.stopped()) return ECANCELED;
    if (depth > 64) return ELOOP;
    if (!folder) {
        UniqueFd fd(::openat(at, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644));
        if (!fd.isValid()) return errno;
        uint64_t got = 0;
        if (const int e = getOn(d, on, fd.get(), [&](size_t n) { got += n; job.moved(n); }, job.hooks.stop)) return e;
        if (!came) return 0;
        if (what.size < 0xFFFFFFFFu && got != what.size) return EIO;   // (over 4 GB the device may not say)
        if (::fsync(fd.get()) != 0) return errno;
        (*came)[on] = what;
        return 0;
    }
    if (::mkdirat(at, name.c_str(), 0755) != 0) return errno;
    UniqueFd into(::openat(at, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!into.isValid()) return errno;
    std::vector<Listed> in;
    if (const int e = listOn(d, on, in)) return e;
    for (const auto& i : in)
        if (const int e = download(d, on + "/" + i.name, i, into.get(), i.name, job, came, depth + 1)) return e;
    if (came) (void)::fsync(into.get());
    return 0;
}

// Deletes from the device what came from there, and the folders that leaves empty. What's
// new or changed since stays: ENOTEMPTY.
int removeCame(Device& d, const std::string& on, const Listed& what, const Came& came, int depth = 0) {
    if (!what.folder) {
        const auto it = came.find(on);
        if (it == came.end() || it->second.size != what.size || it->second.mtime != what.mtime) return ENOTEMPTY;
        return simpleOn(d, Op::Remove, {on});
    }
    if (depth > 64) return ELOOP;
    std::vector<Listed> in;
    if (const int e = listOn(d, on, in)) return e;
    int first = 0;
    for (const auto& i : in)
        if (const int e = removeCame(d, on + "/" + i.name, i, came, depth + 1); e && !first) first = e;
    if (first) return first;
    if (const int e = listOn(d, on, in)) return e;               // (removing a folder takes all that's in it)
    return in.empty() ? simpleOn(d, Op::Remove, {on}) : ENOTEMPTY;
}

// What's called `name` in a folder of the device's.
int findOn(Device& d, const std::string& folder, const std::string& name, Listed& out) {
    std::vector<Listed> in;
    if (const int e = listOn(d, folder, in)) return e;
    const auto it = std::find_if(in.begin(), in.end(), [&](const Listed& l) { return l.name == name; });
    if (it == in.end()) return ENOENT;
    out = *it;
    return 0;
}

// From `at`/`name` here (a file or a folder) to `folder` on the device, as `as`.
int upload(Device& d, int at, const std::string& name, const std::string& folder, const std::string& as, Job& job, int depth = 0) {
    if (job.stopped()) return ECANCELED;
    if (depth > 64) return ELOOP;
    struct stat st{};
    if (::fstatat(at, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return errno;
    if (S_ISREG(st.st_mode)) {
        UniqueFd fd(::openat(at, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!fd.isValid()) return errno;
        return putOn(d, folder, as, fd.get(), static_cast<uint64_t>(st.st_size), [&](size_t n) { job.moved(n); }, job.hooks.stop);
    }
    if (!S_ISDIR(st.st_mode)) return EFTYPE;                    // (a link, a device: not to a phone)
    if (const int e = simpleOn(d, Op::Folder, {folder, as})) return e;
    // (From here a name that's taken isn't the one to ask about: two that differ in case, where that's the same.)
    UniqueFd dir(::openat(at, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!dir.isValid()) return errno;
    std::vector<std::string> in;
    if (DIR* dd = ::fdopendir(::dup(dir.get()))) {
        while (const dirent* e = ::readdir(dd))
            if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) in.emplace_back(e->d_name);
        ::closedir(dd);
    }
    std::sort(in.begin(), in.end());
    const std::string under = folder.empty() ? as : folder + "/" + as;
    for (const auto& n : in)
        if (const int e = upload(d, dir.get(), n, under, n, job, depth + 1)) return e == EEXIST ? -EEXIST : e;
    return 0;
}

// The same for one that was asked for by name: as it is there now, not as it was listed.
int removeMoved(Device& d, const std::string& folder, const std::string& name, const Came& came) {
    Listed now;
    if (const int e = findOn(d, folder, name, now)) return e;
    return removeCame(d, folder.empty() ? name : folder + "/" + name, now, came);
}
// A rename in `path`'s folder is on the disk.
void keepFolder(const std::string& path) {
    const UniqueFd fd(::open(split(path).first.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.isValid()) (void)::fsync(fd.get());
}

// What's to be replaced on the device goes to the Trash here first, whole: there it has
// none. Put back, it's in the home folder.
int keepHere(const Areas& areas, Device& d, const std::string& folder, const std::string& name, Job& job) {
    Listed old;
    if (const int e = findOn(d, folder, name, old)) return e;
    fileops::Staging s;
    if (const int e = fileops::stage(areas, areas.home(), s)) return e;
    const std::string on = folder.empty() ? name : folder + "/" + name;
    fileops::Progress unseen;                                    // (its bytes aren't the copy's)
    Hooks quiet;
    quiet.stop = job.hooks.stop;
    Job aside{quiet, {}, unseen};
    Came came;
    int e = download(d, on, old, s.fd.get(), name, aside, &came);
    std::string kept;
    if (!e) {
        const Outcome landed = fileops::land(areas, s, "", quiet);   // (a name that's taken in the home folder: another)
        if (landed.done != 1 || landed.changes.empty()) e = landed.error ? landed.error : EIO;
        else kept = landed.changes.back().to;
    }
    fileops::drop(s);
    if (e) return e;
    const Outcome t = fileops::trash(areas, {kept}, Hooks{});
    if (t.done != 1 || t.changes.empty()) return t.error ? t.error : EIO;
    keepFolder(t.changes.back().to);
    return removeMoved(d, folder, name, came);
}

uint64_t sizeHere(int at, const std::string& name, int depth = 0) {
    struct stat st{};
    if (depth > 64 || ::fstatat(at, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return 0;
    if (S_ISREG(st.st_mode)) return static_cast<uint64_t>(st.st_size);
    if (!S_ISDIR(st.st_mode)) return 0;
    UniqueFd dir(::openat(at, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    uint64_t total = 0;
    if (DIR* dd = dir.isValid() ? ::fdopendir(::dup(dir.get())) : nullptr) {
        while (const dirent* e = ::readdir(dd))
            if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) total += sizeHere(dir.get(), e->d_name, depth + 1);
        ::closedir(dd);
    }
    return total;
}

}  // namespace

// ── Open and closed ─────────────────────────────────────────────────────────

namespace {

// `path` started, answering on its descriptor 0.
int startOne(const std::string& root, const std::string& path, const char* name, const std::vector<std::string>& how, std::shared_ptr<Device>& out) {
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return errno;
    UniqueFd ours(sv[0]), theirs(sv[1]);
    const UniqueFd high(::fcntl(theirs.get(), F_DUPFD_CLOEXEC, 10));
    if (!high.isValid()) return EMFILE;
    spawn::Options o;
    o.stdin_fd = high.get();
    auto d = std::make_shared<Device>();
    d->root = root;
    d->pid = spawn::start(path, name, how, o);
    if (d->pid < 0) return ENOENT;
    d->sock = std::move(ours);
    timeval wait{30, 0};                                         // (a phone's first answer can be slow; never forever)
    (void)::setsockopt(d->sock.get(), SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    out = std::move(d);
    return 0;
}

// It says what it is, and is there from now on.
int greet(const std::string& root, std::shared_ptr<Device> d) {
    uint64_t storages = 0;
    if (const int e = d->simple(Op::Hello, {}, &storages)) return e;
    if (storages == 0) return ENXIO;
    timeval longer{120, 0};                                      // (a big file's first bytes, after a listing of thousands)
    (void)::setsockopt(d->sock.get(), SOL_SOCKET, SO_RCVTIMEO, &longer, sizeof(longer));
    std::lock_guard lk(g_mu);
    g_open[root] = std::move(d);
    return 0;
}

}  // namespace

int open(const std::string& root, const std::vector<std::string>& how) {
    close(root);
    const std::string path = program();
    if (path.empty()) return ENOENT;
    std::shared_ptr<Device> d;
    if (const int e = startOne(root, path, "xmtp", how, d)) return e;
    return greet(root, std::move(d));
}

int openShare(const std::string& root, const Share& s) {
    if (!shares::goodComputer(s.computer) || !shares::goodFolder(s.folder) || !shares::goodUser(s.user) || !shares::goodPassword(s.password) || s.port == 0 || (!s.address.empty() && !shares::goodAddress(s.address))) return EINVAL;
    close(root);
    const std::string path = shareProgram();
    if (!canOpenShares()) return ENOTSUP;
    std::shared_ptr<Device> d;
    if (const int e = startOne(root, path, "xsmb", {}, d)) return e;
    d->share = true;
    // (The password goes over the socket: never on a command line, in the environment or a file.)
    uint64_t wire = 0;
    const int e = d->simple(Op::SignIn, {s.address.empty() ? s.computer : s.address, s.folder, s.user, s.password}, &wire, nullptr, s.port);
    if (!d->broken && wire != mtpwire::kShareWire) return EPROTONOSUPPORT;       // (of another day than the desktop)
    if (e) return e;
    return greet(root, std::move(d));
}

int shareFolders(const Share& s, std::vector<std::string>& out) {
    out.clear();
    if (!shares::goodComputer(s.computer) || !shares::goodUser(s.user) || !shares::goodPassword(s.password) || s.port == 0 || (!s.address.empty() && !shares::goodAddress(s.address))) return EINVAL;
    if (!canOpenShares()) return ENOTSUP;
    std::shared_ptr<Device> d;
    if (const int e = startOne("", shareProgram(), "xsmb", {}, d)) return e;
    d->share = true;
    uint64_t wire = 0;
    std::vector<uint8_t> body;
    const int e = d->simple(Op::SignIn, {s.address.empty() ? s.computer : s.address, "", s.user, s.password}, &wire, &body, s.port);
    if (!d->broken && wire != mtpwire::kShareWire) return EPROTONOSUPPORT;
    if (e) return e;
    for (auto& name : mtpwire::split(body))
        if (shares::goodFolder(name) && !name.ends_with('$') && out.size() < 500) out.push_back(std::move(name));
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return ::strcasecmp(a.c_str(), b.c_str()) < 0; });
    return 0;
}

void close(const std::string& root) {
    std::shared_ptr<Device> d;
    {
        std::lock_guard lk(g_mu);
        if (const auto it = g_open.find(root); it != g_open.end()) { d = std::move(it->second); g_open.erase(it); }
    }
    if (d) { std::lock_guard lk(d->mu); d->broken = true; ::shutdown(d->sock.get(), SHUT_RDWR); }
}

void closeAll() {
    std::map<std::string, std::shared_ptr<Device>> all;
    { std::lock_guard lk(g_mu); all.swap(g_open); }
}

bool owns(const std::string& path) {
    std::string on;
    return deviceOf(path, on) != nullptr;
}
bool anyOwned(const std::vector<std::string>& paths) {
    return std::any_of(paths.begin(), paths.end(), [](const std::string& p) { return owns(p); });
}

bool lost(const std::string& root) {
    std::shared_ptr<Device> d;
    {
        std::lock_guard lk(g_mu);
        if (const auto it = g_open.find(root); it != g_open.end()) d = it->second;
    }
    return !d || d->broken;
}

void setProgram(std::string path) { g_program = std::move(path); }
bool canOpenShares() { const std::string p = shareProgram(); return !p.empty() && ::access(p.c_str(), X_OK) == 0; }
void setShareProgram(std::string path) { g_share_program = std::move(path); }

// ── What Files asks ─────────────────────────────────────────────────────────

int list(const std::string& path, std::vector<fileops::Entry>& out, bool hidden) {
    std::string on;
    const auto d = deviceOf(path, on);
    if (!d) return ENOENT;
    std::vector<Listed> in;
    if (const int e = listOn(*d, on, in)) return e;
    out.clear();
    for (const auto& i : in) {
        if (!hidden && i.name[0] == '.') continue;
        fileops::Entry x;
        x.name = i.name;
        x.kind = i.folder ? fileops::Kind::Folder : fileops::Kind::File;
        x.size = static_cast<int64_t>(i.size);
        x.mtime = i.mtime;
        out.push_back(std::move(x));
    }
    return 0;
}

int makeFolder(const std::string& parent, std::string& name) {
    if (!fileops::goodName(name)) return EINVAL;
    std::string on;
    const auto d = deviceOf(parent, on);
    if (!d) return ENOENT;
    const std::string wanted = name;
    for (unsigned n = 2; n < 100; ++n) {
        const int e = simpleOn(*d, Op::Folder, {on, name});
        if (e != EEXIST) return e;
        name = fileops::numbered(wanted, n, true);
    }
    return EEXIST;
}

int readPicture(const std::string& path, std::string& bytes) {
    std::string on;
    const auto d = deviceOf(path, on);
    if (!d) return ENOENT;
    bytes.clear();
    return getOn(*d, on, -1, {}, nullptr, static_cast<size_t>(fileops::kMostPicture), &bytes);
}

uint64_t space(const std::string& path) {
    std::string on;
    const auto d = deviceOf(path, on);
    uint64_t free = 0;
    if (d) (void)simpleOn(*d, Op::Space, {on}, &free);
    return free;
}

static bool sameBytes(const std::string& a, const std::string& b) {
    const UniqueFd one(::open(a.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)), two(::open(b.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat sa{}, sb{};
    if (!one.isValid() || !two.isValid() || ::fstat(one.get(), &sa) != 0 || ::fstat(two.get(), &sb) != 0 || sa.st_size != sb.st_size) return false;
    std::vector<char> x(1u << 16), y(1u << 16);
    for (off_t at = 0; at < sa.st_size;) {
        const ssize_t n = ::pread(one.get(), x.data(), x.size(), at);
        if (n <= 0 || ::pread(two.get(), y.data(), static_cast<size_t>(n), at) != n || std::memcmp(x.data(), y.data(), static_cast<size_t>(n)) != 0) return false;
        at += n;
    }
    return true;
}

int fetch(const std::string& path, std::string& local, std::string& kept) {
    kept.clear();
    std::string on;
    const auto d = deviceOf(path, on);
    if (!d || on.empty()) return ENOENT;
    const char* h = std::getenv("HOME");
    if (!h || !*h) return ENOENT;
    // ~/.cache/freebsdx/devices/<its name>/<the path on it>, made as it's needed (the user's own).
    std::string at = std::string(h) + "/.cache/freebsdx/devices/" + split(d->root).second + "/" + on;
    const auto [folder, name] = split(at);
    for (size_t i = 1; i <= folder.size(); ++i)
        if (i == folder.size() || folder[i] == '/') {
            const std::string part = folder.substr(0, i);
            if (::mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) return errno;
            struct stat st{};
            if (::lstat(part.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return ENOTDIR;   // (not through a link)
        }
    const std::string part = folder + "/.part-" + name;          // (what's there is replaced only once this is whole)
    UniqueFd fd(::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.isValid()) return errno;
    if (const int e = getOn(*d, on, fd.get(), {}, nullptr)) { ::unlink(part.c_str()); return e; }
    // One that was opened before and isn't the same: it may have been changed here, and it's
    // nowhere else. It goes to Downloads, not away.
    if (struct stat st{}; ::lstat(at.c_str(), &st) == 0 && !sameBytes(part, at)) {
        const std::string downloads = std::string(h) + "/Downloads";
        if (::mkdir(downloads.c_str(), 0755) != 0 && errno != EEXIST) { const int e = errno; ::unlink(part.c_str()); return e; }
        int e = EEXIST;
        for (unsigned n = 1; n < 1000 && e == EEXIST; ++n) {
            kept = downloads + "/" + (n == 1 ? name : fileops::numbered(name, n, false));
            e = ::link(at.c_str(), kept.c_str()) == 0 ? 0 : errno;
        }
        if (e) { kept.clear(); ::unlink(part.c_str()); return e; }
    }
    if (::rename(part.c_str(), at.c_str()) != 0) { const int e = errno; ::unlink(part.c_str()); return e; }
    local = at;
    return 0;
}

Outcome copy(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks, bool move) {
    Job job{hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    std::string to_on;
    const auto to = deviceOf(folder, to_on);

    if (!to) {                                                   // from a device, to here
        for (const auto& item : items) {
            std::string on;
            const auto d = deviceOf(item, on);
            if (!d || on.empty()) { job.count(split(item).second, d ? EPERM : EXDEV); continue; }
            const auto [parent_on, name] = split(on);
            std::vector<Listed> in;
            int e = listOn(*d, on.find('/') == std::string::npos ? "" : parent_on, in);
            const auto it = std::find_if(in.begin(), in.end(), [&, n = name](const Listed& l) { return l.name == n; });
            if (!e && it == in.end()) e = ENOENT;
            if (e) continue;                                     // (said when it's its turn)
            job.progress.total += sizeOn(*d, on, it->folder, it->size);
        }
        job.progress.item = 0;
        for (const auto& item : items) {
            if (job.stopped()) break;
            std::string on;
            const auto d = deviceOf(item, on);
            if (!d || on.empty()) continue;                      // (counted above)
            const std::string name = split(on).second;
            job.step(name);
            const std::string parent_on = on.find('/') == std::string::npos ? "" : split(on).first;
            Listed what;
            if (const int e = findOn(*d, parent_on, name, what)) { job.count(name, e); continue; }
            fileops::Staging s;
            if (const int e = fileops::stage(areas, folder, s)) { job.count(name, e); break; }   // (nowhere to put any)
            Came came;
            int e = download(*d, on, what, s.fd.get(), name, job, move ? &came : nullptr);
            if (e) { fileops::drop(s); job.count(name, e); continue; }
            Outcome landed = fileops::land(areas, s, "", hooks);   // (a name that's taken: asked, as any copy's)
            if (move && landed.done) (void)::fsync(s.to.fd.get());
            fileops::drop(s);
            job.out.skipped += landed.skipped;
            for (auto& c : landed.changes) job.out.changes.push_back(std::move(c));
            if (landed.failed) { job.count(name, landed.error); continue; }
            if (landed.stopped) { job.out.stopped = true; break; }
            if (landed.done == 0) continue;                      // (skipped)
            job.count(name, move ? removeMoved(*d, parent_on, name, came) : 0);
        }
        if (move) job.out.changes.clear();                       // (undone, the copies would go and the originals are gone)
        return job.out;
    }

    // To a device, from here.
    for (const auto& item : items) {
        if (owns(item)) { job.count(split(item).second, EXDEV); continue; }   // (one device to another: not yet)
        const auto [parent, name] = split(item);
        int e = 0;
        const fileops::Dir dir = areas.open(parent, false, e);
        if (dir.fd.isValid()) job.progress.total += sizeHere(dir.fd.get(), name);
    }
    for (const auto& item : items) {
        if (job.stopped()) break;
        if (owns(item)) continue;
        const auto [parent, name] = split(item);
        job.step(name);
        int e = fileops::goodName(name) ? 0 : EINVAL;
        const fileops::Dir dir = e ? fileops::Dir{} : areas.open(parent, false, e);
        if (e) { job.count(name, e); continue; }
        struct stat st{};
        const bool is_folder = ::fstatat(dir.fd.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
        std::string as = name;
        bool skip = false;
        for (unsigned n = 2;; ++n) {
            e = upload(*to, dir.fd.get(), name, to_on, as, job);
            if (e != EEXIST) break;
            Listed there;
            const bool old_folder = findOn(*to, to_on, as, there) == 0 ? there.folder : is_folder;
            const auto choice = hooks.ask ? hooks.ask(as, old_folder) : fileops::Choice::Skip;
            if (choice == fileops::Choice::Stop) { job.out.stopped = true; break; }
            if (choice == fileops::Choice::Skip) { skip = true; break; }
            if (choice == fileops::Choice::Replace) {
                // On a phone there's no Trash, and nothing can be renamed: it's in the Trash here
                // before it goes there, also if the new one then doesn't fit.
                if (const int r = keepHere(areas, *to, to_on, as, job)) { e = r == EEXIST ? EIO : r; break; }
                continue;
            }
            as = fileops::numbered(name, n, is_folder);
        }
        if (job.out.stopped) break;
        if (skip) { ++job.out.skipped; continue; }
        if (e == -EEXIST) e = EEXIST;
        job.count(name, e);
        if (e == 0 && move) {                                    // the original: to the Trash here
            const Outcome t = fileops::trash(areas, {item}, Hooks{});
            for (const auto& c : t.changes) job.out.changes.push_back(c);
        }
    }
    return job.out;
}

Outcome remove(const std::vector<std::string>& items, const Hooks& hooks) {
    Job job{hooks, {}, {}};
    job.progress.items = static_cast<uint32_t>(items.size());
    for (const auto& item : items) {
        if (job.stopped()) break;
        std::string on;
        const auto d = deviceOf(item, on);
        const std::string name = split(item).second;
        job.step(name);
        job.count(name, !d ? ENOENT : on.empty() ? EPERM : simpleOn(*d, Op::Remove, {on}));
    }
    return job.out;
}

std::string sayRemoved(const Outcome& o) {
    auto items = [](uint32_t n) { return std::to_string(n) + (n == 1 ? " item" : " items"); };
    std::string s;
    if (o.failed) s = (o.failed == 1 ? "“" + o.failed_name + "”" : items(o.failed)) + " couldn't be deleted. " + fileops::errorText(o.error);
    if (o.stopped) s += std::string(s.empty() ? "" : " ") + "Stopped.";
    if (o.done || s.empty()) s = items(o.done) + " deleted." + (s.empty() ? "" : " " + s);
    return s;
}

}  // namespace fbx::xserver::mediaops
