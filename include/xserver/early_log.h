#pragma once
// xsessiond's lines from before syslogd is up (docs/xsessiond-design.md, "Before the network").
//
// rc starts xsessiond before the network, so that the sign-in screen comes first, and
// syslogd comes after the network (its REQUIRE: netif). daemon -S gives each line to
// syslog(3) as it comes, and what came before syslogd was up was lost: "the sign-in
// screen started", with its time, among it. So at a start by rc (XSESSIOND_EARLY_LOG=1)
// with no syslogd yet, xsessiond's output goes to a keeper of its own: a process, so a
// crash of xsessiond loses nothing, and init's child, not xsessiond's (nothing for it to
// collect; `pgrep -x xsessiond` finds it too: -o is xsessiond). It keeps each line with the time it was written
// until syslogd's socket takes them, in the order they came, under daemon -S's name
// and number; after that, each line goes on to daemon -S as before. At most kMaxLines
// are kept (the oldest go, and that's said), and syslogd is waited for kWaitSeconds at
// most: then what's kept goes to daemon -S, without its times.
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <ctime>
#include <cstring>
#include <deque>
#include <format>
#include <string>
#include <string_view>

namespace fbx::xserver::early_log {

inline constexpr const char* kSocket = "/var/run/log";   // syslogd's own
inline constexpr size_t kMaxLines = 2000, kMaxLine = 1000;
inline constexpr int kPriority = 3 * 8 + 5;                // daemon.notice: what daemon -S says
inline constexpr int kWaitSeconds = 300;

struct Line {
    time_t at = 0;
    std::string text;
};

// One line as syslogd takes it from its socket: the time it was written (RFC 3164's,
// which syslogd keeps unless it's started with -T), then daemon -S's name and number.
inline std::string format(const Line& l, std::string_view tag, pid_t pid) {
    struct tm tm{};
    char when[32] = "";
    if (::localtime_r(&l.at, &tm)) std::strftime(when, sizeof(when), "%b %e %H:%M:%S", &tm);
    return std::format("<{}>{} {}[{}]: {}", kPriority, std::string_view(when), tag, static_cast<long>(pid), l.text);
}

// What was read, cut into lines; the last part waits for its end. A line too long is
// cut (as syslog(3) would).
class Lines {
public:
    template <class Each> void feed(std::string_view s, Each each) {
        for (const char c : s) {
            if (c == '\n') { each(take()); continue; }
            if (part_.size() < kMaxLine) part_ += c;
        }
    }
    template <class Each> void end(Each each) {
        if (!part_.empty()) each(take());
    }

private:
    std::string take() { std::string l; l.swap(part_); return l; }
    std::string part_;
};

// syslogd's socket, if it takes lines now; -1 if not.
inline int connectTo(const std::string& path) {
    sockaddr_un a{};
    if (path.size() >= sizeof(a.sun_path)) return -1;
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return -1; }
    return fd;
}

// syslogd takes lines now. Not "its socket is there": cleanvar keeps /var/run/log from the
// start before (it skips logging sockets), and that one refuses until syslogd binds anew.
inline bool syslogdUp(const std::string& path) {
    const int fd = connectTo(path);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

inline void writeAll(int fd, std::string_view s) {
    while (!s.empty()) {
        const ssize_t n = ::write(fd, s.data(), s.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;                               // (daemon -S is gone: nobody to tell)
        s.remove_prefix(static_cast<size_t>(n));
    }
}

// The keeper: reads `in` until nobody writes to it. Its lines wait, with their times,
// until `sock` takes them; after that they go to `out`. `tick_ms`: how often syslogd is
// looked for (tests: less). Returns how many lines syslogd was given.
inline size_t keep(int in, int out, const std::string& sock, std::string_view tag, pid_t pid,
                   int wait_s = kWaitSeconds, int tick_ms = 250) {
    std::deque<Line> kept;
    size_t dropped = 0, given = 0;
    bool open = true, handed = false;
    const auto started = std::chrono::steady_clock::now();
    Lines lines;
    const auto got = [&](std::string line) {
        if (handed) return writeAll(out, line + "\n");
        if (kept.size() >= kMaxLines) kept.pop_front(), ++dropped;
        kept.push_back({::time(nullptr), std::move(line)});
    };
    // To syslogd, all of it, in order; false if it isn't there yet.
    const auto hand = [&]() -> bool {
        const int fd = connectTo(sock);
        if (fd < 0) return false;
        if (dropped > 0) kept.push_front({kept.empty() ? ::time(nullptr) : kept.front().at,
                                          std::format("({} earlier lines left out: too many before the system log was up)", dropped)});
        // Never waited on for long: a syslogd that takes nothing mustn't hold up xsessiond,
        // whose lines would wait in the pipe. What it doesn't take goes on, without times.
        bool taking = true;
        for (const Line& l : kept) {
            if (!taking) { writeAll(out, l.text + "\n"); continue; }
            const std::string m = format(l, tag, pid);
            taking = false;
            for (int tries = 0; tries < 100; ++tries) {          // (1 s for room in its socket)
                if (::send(fd, m.data(), m.size(), MSG_DONTWAIT) >= 0) { ++given, taking = true; break; }
                if (errno != ENOBUFS && errno != EAGAIN && errno != EINTR) break;
                ::usleep(10 * 1000);
            }
            if (!taking) writeAll(out, l.text + "\n");
        }
        ::close(fd);
        kept.clear();
        return true;
    };
    while (open || !handed) {
        if (!handed) {
            if (hand()) handed = true;
            else if (std::chrono::steady_clock::now() - started >= std::chrono::seconds(wait_s)) {   // no syslogd: to daemon -S, as before
                for (const Line& l : kept) writeAll(out, l.text + "\n");
                kept.clear();
                handed = true;
            }
        }
        if (!open) {                                           // (it ended before syslogd came)
            if (!handed) ::usleep(static_cast<useconds_t>(tick_ms) * 1000);
            continue;
        }
        pollfd p{in, POLLIN, 0};
        const int r = ::poll(&p, 1, handed ? -1 : tick_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) continue;
        char b[4096];
        const ssize_t n = ::read(in, b, sizeof(b));
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) {                                          // nobody writes any more
            open = false;
            lines.end(got);
            continue;
        }
        lines.feed({b, static_cast<size_t>(n)}, got);
    }
    return given;
}

// First thing in main(), before any thread: at a start by rc (XSESSIOND_EARLY_LOG=1)
// with syslogd not up yet, stdout and stderr go to a keeper. Anything else: as ever.
inline void start(const char* sock = kSocket) {
    const char* asked = ::getenv("XSESSIOND_EARLY_LOG");
    if (!asked || std::strcmp(asked, "1") != 0) return;
    if (const char* s = ::getenv("XSESSIOND_EARLY_LOG_SOCKET"); s && s[0] == '/') sock = s;   // (tests)
    if (syslogdUp(sock)) return;                            // syslogd is up
    int p[2];
    if (::pipe2(p, O_CLOEXEC) != 0) return;
    const int out = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (out < 0) { ::close(p[0]), ::close(p[1]); return; }
    const pid_t daemon_pid = ::getppid();                   // (daemon -S's number, as on its own lines)
    const pid_t k = ::fork();
    if (k < 0) { ::close(p[0]), ::close(p[1]), ::close(out); return; }
    if (k == 0) {
        const pid_t g = ::fork();                           // (init's, from here on)
        if (g != 0) ::_exit(g > 0 ? 0 : 1);
        ::signal(SIGHUP, SIG_IGN), ::signal(SIGINT, SIG_IGN), ::signal(SIGPIPE, SIG_IGN);
        ::close(p[1]);
        if (const int nul = ::open("/dev/null", O_RDWR); nul >= 0) {
            for (int fd = 0; fd <= 2; ++fd) ::dup2(nul, fd);
            if (nul > 2) ::close(nul);
        }
        (void)keep(p[0], out, sock, "xsessiond", daemon_pid);
        ::_exit(0);
    }
    int st = 0;
    while (::waitpid(k, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { ::close(p[0]), ::close(p[1]), ::close(out); return; }   // (no keeper: as ever)
    ::signal(SIGPIPE, SIG_IGN);                             // (a keeper gone mustn't take xsessiond along)
    ::dup2(p[1], STDOUT_FILENO);
    ::dup2(p[1], STDERR_FILENO);
    ::close(p[0]), ::close(p[1]), ::close(out);
}

}  // namespace fbx::xserver::early_log
