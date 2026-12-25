// xinstalld — puts FreeBSD-X on a disk: the installer's root part.
//
//   xinstalld disks                is this the live stick, then the disks, one a line:
//                                  name, bytes, why not, model
//   xinstalld run     < answers    install; for xsessiond, on the live stick only
//   xinstalld dry-run < answers    the same without touching a disk: what it would run,
//                                  with made-up progress (tests, and trying the pages)
//
// It refuses to install unless this system is the live stick (/etc/freebsdx-live).
// How it goes is in /var/run/freebsdx-install (Status::text), the whole story in
// /var/log/freebsdx-install.log; no password is in either. SIGTERM cancels.

#include "xserver/install_run.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <libgeom.h>

#include <fstream>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace fbx::xserver::install;

namespace {

constexpr const char* kLiveMark = "/etc/freebsdx-live";
constexpr const char* kPackages = "/usr/local/share/freebsdx-live/repos";
constexpr const char* kExtras = "/usr/local/share/freebsdx-live/extras";    // one package name a line

volatile std::sig_atomic_t g_cancel = 0;
void onTerm(int) { g_cancel = 1; }

const char* config(const gconf& c, const char* name) {
    const gconfig* g = nullptr;
    LIST_FOREACH(g, &c, lg_config)
        if (std::strcmp(g->lg_name, name) == 0) return g->lg_val;
    return nullptr;
}

// The DISK providers under `p`: itself, or what its geom is made of.
void below(const gprovider* p, std::set<std::string>& out) {
    if (!p || !p->lg_geom) return;
    if (std::strcmp(p->lg_geom->lg_class->lg_name, "DISK") == 0) { out.insert(p->lg_name); return; }
    const gconsumer* c = nullptr;
    LIST_FOREACH(c, &p->lg_geom->lg_consumer, lg_consumer) below(c->lg_provider, out);
}

// Was Windows on this computer (on any disk but the stick)? Asked before anything is erased.
bool windowsWasHere() {
    gmesh mesh{};
    if (geom_gettree(&mesh) != 0) return false;
    bool yes = false;
    const gclass* cl = nullptr;
    const ggeom* gp = nullptr;
    const gprovider* pp = nullptr;
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) {
        if (std::strcmp(cl->lg_name, "PART") != 0) continue;
        LIST_FOREACH(gp, &cl->lg_geom, lg_geom) LIST_FOREACH(pp, &gp->lg_provider, lg_provider) {
            const char* type = config(pp->lg_config, "type");
            const char* attrib = config(pp->lg_config, "attrib");
            yes = yes || (type && windowsPartition(type, attrib && std::strstr(attrib, "active")));
        }
    }
    geom_deletetree(&mesh);
    return yes;
}

std::vector<Disk> disks() {
    std::vector<Disk> out;
    gmesh mesh{};
    if (geom_gettree(&mesh) != 0) return out;
    // Which disks what's mounted is on, whatever name it was mounted by (a label…).
    std::set<std::string> live, mounted;
    struct statfs* fs = nullptr;
    const int n = ::getmntinfo(&fs, MNT_NOWAIT);
    const gclass* cl = nullptr;
    const ggeom* gp = nullptr;
    const gprovider* pp = nullptr;
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) LIST_FOREACH(gp, &cl->lg_geom, lg_geom)
        LIST_FOREACH(pp, &gp->lg_provider, lg_provider)
            for (int i = 0; i < n; ++i)
                if (std::string("/dev/") + pp->lg_name == fs[i].f_mntfromname)
                    below(pp, std::strcmp(fs[i].f_mntonname, "/") == 0 ? live : mounted);
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) {
        if (std::strcmp(cl->lg_name, "DISK") != 0) continue;
        LIST_FOREACH(gp, &cl->lg_geom, lg_geom) LIST_FOREACH(pp, &gp->lg_provider, lg_provider) {
            Disk d;
            d.name = pp->lg_name;
            d.bytes = static_cast<uint64_t>(pp->lg_mediasize);
            if (const char* m = config(pp->lg_config, "descr")) d.model = m;
            std::ranges::replace_if(d.model, [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
            d.live = live.contains(d.name);
            // Open for writing or by one alone: mounted, swapped to, or a pool's (r1w1e2).
            const char* mode = pp->lg_mode ? pp->lg_mode : "";
            const char* w = std::strchr(mode, 'w');
            const char* e = std::strchr(mode, 'e');
            d.in_use = mounted.contains(d.name) || !w || !e || std::atoi(w + 1) != 0 || std::atoi(e + 1) != 0;
            if (!d.live && !d.in_use) {
                const int fd = ::open(("/dev/" + d.name).c_str(), O_RDWR | O_CLOEXEC);
                if (fd >= 0) ::close(fd);
                else d.read_only = errno == EROFS || errno == EPERM;
            }
            if (goodDiskName(d.name)) out.push_back(std::move(d));
        }
    }
    geom_deletetree(&mesh);
    std::ranges::sort(out, {}, &Disk::name);
    return out;
}

bool writeWhole(const std::string& path, const std::string& text, mode_t mode, int how = O_TRUNC) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | how | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < text.size()) {
        const ssize_t k = ::write(fd, text.data() + done, text.size() - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { ::close(fd); return false; }
        done += static_cast<size_t>(k);
    }
    const bool ok = ::fchmod(fd, mode) == 0 && ::fsync(fd) == 0;
    return ::close(fd) == 0 && ok;
}

class FileOps : public RunOps {
public:
    FileOps(std::string status, const std::string& log) : status_(std::move(status)), log_(std::fopen(log.c_str(), "we")) {}
    ~FileOps() override { if (log_) std::fclose(log_); }
    FileOps(const FileOps&) = delete;
    FileOps& operator=(const FileOps&) = delete;
    // Whole, or as it was: the app reads it while it changes.
    void publish(const Status& s) override {
        const std::string tmp = status_ + ".new";
        (void)::unlink(tmp.c_str());                     // (one an earlier run left)
        if (writeWhole(tmp, s.text() + "pid=" + std::to_string(::getpid()) + "\n", 0644, O_EXCL)) (void)std::rename(tmp.c_str(), status_.c_str());
    }
    void log(const std::string& line) override {
        if (!log_) return;
        char when[16];
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        std::strftime(when, sizeof(when), "%H:%M:%S", ::localtime_r(&now, &tm));
        std::fprintf(log_, "%s %s\n", when, line.c_str());
        std::fflush(log_);
    }
    bool cancelled() override { return g_cancel != 0; }

private:
    std::string status_;
    std::FILE* log_;
};

class RealOps final : public FileOps {
public:
    using FileOps::FileOps;
    bool write(const std::string& path, const std::string& text) override {
        for (size_t i = path.find('/', kTarget.size() + 1); i != std::string::npos; i = path.find('/', i + 1))
            (void)::mkdir(path.substr(0, i).c_str(), 0755);
        return writeWhole(path, text, 0644);
    }
    int run(const std::vector<std::string>& argv, const std::string& input,
            const std::function<void(std::string_view)>& line) override {
        int in[2], out[2];
        if (::pipe2(in, O_CLOEXEC) != 0) return -1;
        if (::pipe2(out, O_CLOEXEC) != 0) { ::close(in[0]); ::close(in[1]); return -1; }
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, out[1], STDERR_FILENO);
        posix_spawn_file_actions_addclosefrom_np(&fa, 3);
        posix_spawnattr_t at;                       // (a group of its own, to end with what it started)
        posix_spawnattr_init(&at);
        sigset_t def;
        sigemptyset(&def);
        for (const int s : {SIGTERM, SIGPIPE, SIGINT}) sigaddset(&def, s);
        posix_spawnattr_setsigdefault(&at, &def);
        posix_spawnattr_setpgroup(&at, 0);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF);
        std::vector<char*> v;
        for (const auto& a : argv) v.push_back(const_cast<char*>(a.c_str()));
        v.push_back(nullptr);
        std::array<char*, 4> env{const_cast<char*>("PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin"),
                                 const_cast<char*>("HOME=/root"), const_cast<char*>("LC_ALL=C"), nullptr};
        pid_t pid = -1;
        const int rc = ::posix_spawn(&pid, argv[0].c_str(), &fa, &at, v.data(), env.data());
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);
        ::close(in[0]);
        ::close(out[1]);
        if (rc == 0 && !input.empty()) (void)!::write(in[1], input.data(), input.size());   // (a hash: fits a pipe)
        ::close(in[1]);
        if (rc != 0) { ::close(out[0]); return -1; }
        // Letting go of the disk after a cancel runs commands too: they aren't cut short.
        const bool was_cancelled = g_cancel != 0;
        bool told = false;
        std::string text;
        char buf[4096];
        for (;;) {
            if (g_cancel && !was_cancelled && !told) { (void)::killpg(pid, SIGTERM); told = true; }
            pollfd p{out[0], POLLIN, 0};
            const int r = ::poll(&p, 1, 200);
            if (r <= 0) continue;
            const ssize_t k = ::read(out[0], buf, sizeof(buf));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            text.append(buf, static_cast<size_t>(k));
            for (size_t nl; (nl = text.find_first_of("\r\n")) != std::string::npos; text.erase(0, nl + 1))
                line(std::string_view(text).substr(0, nl));
        }
        if (!text.empty()) line(text);
        ::close(out[0]);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
};

// Nothing run, nothing written but the status and the log. FBX_INSTALL_PACE: ms a
// step (20); FBX_INSTALL_FAIL: the step whose command has this in it fails.
class DryOps final : public FileOps {
public:
    using FileOps::FileOps;
    bool write(const std::string&, const std::string&) override { wait(); return true; }
    int run(const std::vector<std::string>& argv, const std::string&, const std::function<void(std::string_view)>& line) override {
        std::string cmd;
        for (const auto& a : argv) cmd += a + " ";
        if (const char* f = std::getenv("FBX_INSTALL_FAIL"); f && *f && cmd.find(f) != std::string::npos) {
            line("made up: this step was asked to fail");
            return 1;
        }
        const bool big = std::ranges::find(argv, "install") != argv.end();
        for (int i = 1; big && i <= 40 && !cancelled(); ++i) {
            line("[" + std::to_string(i) + "/40] Extracting made-up-" + std::to_string(i));
            wait();
        }
        wait();
        return 0;
    }

private:
    static void wait() {
        const char* p = std::getenv("FBX_INSTALL_PACE");
        const long ms = p && *p ? std::strtol(p, nullptr, 10) : 20;
        const timespec t{ms / 1000, (ms % 1000) * 1'000'000};
        (void)::nanosleep(&t, nullptr);
    }
};

std::string everythingFrom(int fd) {
    std::string s;
    char buf[1024];
    for (ssize_t k; (k = ::read(fd, buf, sizeof(buf))) > 0 && s.size() < 16384;) s.append(buf, static_cast<size_t>(k));
    return s;
}

int usage() {
    std::fprintf(stderr, "usage: xinstalld disks | run | dry-run   (the answers on standard input)\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    const std::string what = argc == 2 ? argv[1] : "";
    if (what == "disks") {
        std::printf("live\t%d\n", ::access(kLiveMark, F_OK) == 0 ? 1 : 0);
        for (const auto& d : disks())
            std::printf("%s\t%ju\t%s\t%s\n", d.name.c_str(), static_cast<uintmax_t>(d.bytes), whyNot(d).c_str(), d.model.c_str());
        return 0;
    }
    if (what != "run" && what != "dry-run") return usage();
    const bool dry = what == "dry-run";
    if (!dry && ::geteuid() != 0) { std::fprintf(stderr, "xinstalld: only root installs\n"); return 1; }
    if (!dry && ::access(kLiveMark, F_OK) != 0) {
        std::fprintf(stderr, "xinstalld: this isn't the live stick: nothing done\n");
        return 1;
    }
    // Where to say how it goes: in a dry run somewhere of the caller's (FBX_INSTALL_DIR).
    std::string status = "/var/run/freebsdx-install", log = "/var/log/freebsdx-install.log";
    if (dry) {
        const char* d = std::getenv("FBX_INSTALL_DIR");
        if (!d || *d != '/') { std::fprintf(stderr, "xinstalld: dry-run needs FBX_INSTALL_DIR, a folder\n"); return 2; }
        status = std::string(d) + "/freebsdx-install";
        log = std::string(d) + "/freebsdx-install.log";
    }
    struct sigaction sa{};
    sa.sa_handler = onTerm;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);
    ::umask(022);

    std::string wrong;
    std::string text = everythingFrom(STDIN_FILENO);
    auto answers = readAnswers(text, wrong);
    ::explicit_bzero(text.data(), text.size());
    std::vector<std::string> bad;
    if (!answers) bad.push_back("The answer \"" + wrong + "\" isn't understood");
    else {
        uint64_t mem = 0;
        size_t len = sizeof(mem);
        (void)::sysctlbyname("hw.physmem", &mem, &len, nullptr, 0);
        answers->memory = mem;
        answers->packages = kPackages;
        if (!dry) {
            std::ifstream more(kExtras);
            for (std::string name; std::getline(more, name);)
                if (!name.empty()) answers->extras.push_back(name);
        }
        answers->clock_local = !dry && windowsWasHere();
        // A dry run may name any disk: it's never opened.
        const auto there = dry ? std::vector<Disk>{{answers->disk, "made up", answers->disk_bytes, false, false, false}} : disks();
        bad = problems(*answers, there);
    }
    const auto finish = [&](RunOps& ops) {
        if (!bad.empty()) {
            Status s;
            s.state = Status::State::Failed;
            s.error = bad.front();
            for (const auto& b : bad) { ops.log("refused: " + b); std::fprintf(stderr, "xinstalld: %s\n", b.c_str()); }
            ops.publish(s);
            return 1;
        }
        const auto steps = plan(*answers);
        ops.log(dry ? "a dry run: nothing is done" : "installing on " + answers->disk);
        if (answers->clock_local) ops.log("Windows was here: the computer's clock is taken as local time");
        return execute(steps, ops).state == Status::State::Done ? 0 : 1;
    };
    if (dry) { DryOps ops(status, log); return finish(ops); }
    RealOps ops(status, log);
    return finish(ops);
}
