#pragma once
// How the root helpers (xinstalld, xrecoverd) do a plan's steps: each command by its argv,
// never a shell, in a group of its own; what it prints read line by line; how it goes in a
// status file, and what was run in a log (never a step's input: it may be a secret).
#include "xserver/install_run.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fbx::xserver::install {

inline volatile std::sig_atomic_t g_cancel = 0;
inline void onTerm(int) { g_cancel = 1; }

inline bool writeWhole(const std::string& path, const std::string& text, mode_t mode, int how = O_TRUNC) {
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

inline std::FILE* startLog(const std::string& log) {
    (void)std::rename(log.c_str(), (log + ".1").c_str());       // (none there: the first try)
    return std::fopen(log.c_str(), "we");
}

class FileOps : public RunOps {
public:
    // The log of the try before stays beside it (.1): tried again after a failure, what failed can still be read.
    FileOps(std::string status, const std::string& log) : status_(std::move(status)), log_(startLog(log)) {}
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

class RealOps : public FileOps {
public:
    using FileOps::FileOps;
    bool write(const std::string& path, const std::string& text) override {
        for (size_t i = path.find('/', 1); i != std::string::npos; i = path.find('/', i + 1))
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
class DryOps : public FileOps {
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

inline std::string everythingFrom(int fd) {
    std::string s;
    char buf[1024];
    for (ssize_t k; (k = ::read(fd, buf, sizeof(buf))) > 0 && s.size() < 16384;) s.append(buf, static_cast<size_t>(k));
    return s;
}

}  // namespace fbx::xserver::install
