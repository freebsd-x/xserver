// xlogd: the desktop's log. What comes in on stdin goes to FILE a line at a
// time, each with the time in front ("13:30:01.245 "), colours taken out; a day
// line opens the log and each new day.
//
//   xlogd [-k N] [-m MB] [-t] FILE
//
//   -k N   keep the last N sessions: FILE goes to FILE.1, FILE.1 to FILE.2 ...
//          before this one starts (FILE.N's is let go)
//   -m MB  hold a session to about MB (default 10; 0: no limit): past it, what
//          was written so far moves to FILE.earlier and FILE starts again, so
//          the newest lines (a crash's) are never the ones dropped
//   -t     empty FILE first (else it's added to)
//
// startx puts the compositor's output through it, and the compositor gives
// what it starts (the shell, the apps, xfetch, the Wayland bridge) the same
// output: one log for the session, in order. xlog reads it. It's a process of
// its own, so what a program wrote just before it crashed still reaches the
// file: it reads until the last writer has gone. Each line is written as it
// comes (no buffer of ours to lose). Ctrl+C in startx's terminal, a hang-up and
// being asked to end (xsessiond asks a whole session to, all of it at once) are
// for the desktop, not for this: how that closed is logged too, and it ends when
// its input does.

#include "xserver/xlogd.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace xl = fbx::xserver::xlogd;

namespace {

std::string g_file;
int g_out = -1;
std::string g_day;
long long g_written = 0;   // bytes in FILE
long long g_limit = 10LL * 1024 * 1024;

int openFile(bool truncate) {
    const int fd = ::open(g_file.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | (truncate ? O_TRUNC : 0), 0600);
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0) return g_written = 0, fd;
    g_written = static_cast<long long>(st.st_size);
    // The person's own: one made before, that others could read, is closed to them now.
    if (S_ISREG(st.st_mode) && (st.st_mode & 077) != 0) (void)::fchmod(fd, 0600);
    return fd;
}

void writeAll(const std::string& s) {
    std::size_t done = 0;
    while (done < s.size()) {
        const ssize_t n = ::write(g_out, s.data() + done, s.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;   // (a full disk: the line is lost, not the program)
        done += static_cast<std::size_t>(n);
    }
    g_written += static_cast<long long>(s.size());
}

// Past the limit: what's there moves aside (replacing an earlier part), and on.
void holdToLimit() {
    if (g_limit <= 0 || g_written < g_limit) return;
    if (::rename(g_file.c_str(), xl::earlier(g_file).c_str()) != 0) return;
    const int fd = openFile(true);
    if (fd < 0) return;   // (on in the moved file, which is still open)
    ::close(g_out);
    g_out = fd;
    writeAll("=== (continued: what came before is in " + xl::earlier(g_file) + ") ===\n");
}

void emit(std::string_view line) {
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    const std::string today = xl::day(ts.tv_sec);
    if (today != g_day) {
        writeAll(xl::dayLine(ts.tv_sec, g_day.empty()));
        g_day = today;
    }
    writeAll(xl::stamped(line, ts.tv_sec, static_cast<int>(ts.tv_nsec / 1000000)));
    holdToLimit();
}

// FILE → FILE.1 → ... → FILE.keep (each with its .earlier part); FILE.keep's goes.
void rotate(int keep) {
    struct stat st{};
    if (::stat(g_file.c_str(), &st) != 0 || st.st_size == 0) return;   // nothing to keep
    (void)::unlink(xl::kept(g_file, keep).c_str());
    (void)::unlink(xl::earlier(xl::kept(g_file, keep)).c_str());
    for (int i = keep - 1; i >= 1; --i) {
        (void)::rename(xl::kept(g_file, i).c_str(), xl::kept(g_file, i + 1).c_str());
        (void)::rename(xl::earlier(xl::kept(g_file, i)).c_str(), xl::earlier(xl::kept(g_file, i + 1)).c_str());
    }
    (void)::rename(g_file.c_str(), xl::kept(g_file, 1).c_str());
    (void)::rename(xl::earlier(g_file).c_str(), xl::earlier(xl::kept(g_file, 1)).c_str());
    for (int i = 1; i <= keep; ++i)
        for (const auto& f : {xl::kept(g_file, i), xl::earlier(xl::kept(g_file, i))}) (void)::chmod(f.c_str(), 0600);
}

int usage() {
    std::fprintf(stderr, "usage: xlogd [-k N] [-m MB] [-t] FILE   (lines on stdin, timed, into FILE; read with xlog)\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    bool truncate = false;
    int keep = 0;
    int ch;
    while ((ch = ::getopt(argc, argv, "k:m:t")) != -1) {
        switch (ch) {
            case 'k': keep = std::atoi(optarg); break;
            case 'm': g_limit = std::atoll(optarg) * 1024 * 1024; break;
            case 't': truncate = true; break;
            default: return usage();
        }
    }
    if (optind + 1 != argc || keep < 0) return usage();
    g_file = argv[optind];
    for (int sig : {SIGINT, SIGHUP, SIGQUIT, SIGTERM, SIGPIPE}) ::signal(sig, SIG_IGN);

    if (keep > 0) rotate(keep);
    g_out = openFile(truncate);
    if (g_out < 0) {
        std::fprintf(stderr, "xlogd: %s: %s\n", g_file.c_str(), std::strerror(errno));
        // Nothing to write to: drain stdin anyway, so the programs writing aren't stopped.
        char sink[4096];
        while (::read(STDIN_FILENO, sink, sizeof(sink)) > 0 || errno == EINTR) {}
        return 1;
    }

    constexpr std::size_t kLongest = 64 * 1024;   // a longer line is cut into pieces
    std::string pending;
    char buf[8192];
    while (true) {
        // A line with no end yet (a prompt, a crash mid-line) is written after a moment.
        pollfd p{STDIN_FILENO, POLLIN, 0};
        const int ready = ::poll(&p, 1, pending.empty() ? -1 : 300);
        if (ready < 0 && errno == EINTR) continue;
        if (ready == 0) { emit(pending); pending.clear(); continue; }
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pending.append(buf, static_cast<std::size_t>(n));
        std::size_t start = 0;
        for (std::size_t nl; (nl = pending.find('\n', start)) != std::string::npos; start = nl + 1)
            emit(std::string_view(pending).substr(start, nl - start));
        pending.erase(0, start);
        while (pending.size() > kLongest) { emit(std::string_view(pending).substr(0, kLongest)); pending.erase(0, kLongest); }
    }
    if (!pending.empty()) emit(pending);
    return 0;
}
