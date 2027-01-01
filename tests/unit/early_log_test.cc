// xsessiond's lines from before syslogd is up (early_log.h): kept with their times, in
// order, given to syslogd's socket when it's there, then passed on; without it, passed on.
#include "xserver/early_log.h"

#include <gtest/gtest.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <atomic>
#include <chrono>
#include <poll.h>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace el = fbx::xserver::early_log;

namespace {

std::string tmpPath(const char* what) {
    // (TMPDIR's if set: on ZFS, not the small /tmp in memory. A socket's path is short, though.)
    const char* d = std::getenv("TMPDIR");
    std::string dir = d && d[0] == '/' && std::strlen(d) < 60 ? d : "/tmp";
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    return dir + "/early_log_test." + std::to_string(::getpid()) + "." + what;
}

// A made-up syslogd: its socket, bound now.
int bindLog(const std::string& path) {
    ::unlink(path.c_str());
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    EXPECT_GE(fd, 0);
    EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)), 0);
    const int big = 1 << 20;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    return fd;
}

// A syslogd reading as it comes, until stop().
struct Reader {
    explicit Reader(int fd) : fd_(fd), t_([this] { while (!done_) { auto g = received(fd_, 50); got_.insert(got_.end(), g.begin(), g.end()); } }) {}
    std::vector<std::string> stop() { done_ = true; t_.join(); auto g = received(fd_, 0); got_.insert(got_.end(), g.begin(), g.end()); return got_; }
    static std::vector<std::string> received(int fd, int wait_ms);
    int fd_;
    std::atomic<bool> done_{false};
    std::vector<std::string> got_;
    std::thread t_;
};

std::vector<std::string> received(int fd) { return Reader::received(fd, 0); }

std::vector<std::string> Reader::received(int fd, int wait_ms) {
    if (wait_ms > 0) { pollfd p{fd, POLLIN, 0}; (void)::poll(&p, 1, wait_ms); }
    std::vector<std::string> got;
    for (char b[4096];;) {
        const ssize_t n = ::recv(fd, b, sizeof(b), MSG_DONTWAIT);
        if (n <= 0) break;
        got.emplace_back(b, static_cast<size_t>(n));
    }
    return got;
}

std::string readAll(int fd) {
    std::string s;
    for (char b[4096];;) {
        const ssize_t n = ::read(fd, b, sizeof(b));
        if (n <= 0) break;
        s.append(b, static_cast<size_t>(n));
    }
    return s;
}

void say(int fd, const std::string& s) { ASSERT_EQ(::write(fd, s.data(), s.size()), static_cast<ssize_t>(s.size())); }

}  // namespace

TEST(EarlyLog, ALineIsWhatSyslog3WouldSendWithItsOwnTime) {
    ::setenv("TZ", "UTC", 1);
    ::tzset();
    // 2027-01-01 09:05:07 UTC: the day is padded as RFC 3164 and syslogd's strptime want it.
    EXPECT_EQ(el::format({1798794307, "the sign-in screen started"}, "xsessiond", 42),
              "<29>Jan  1 09:05:07 xsessiond[42]: the sign-in screen started");
}

TEST(EarlyLog, KeptLinesGoToSyslogdInOrderThenLinesArePassedOn) {
    const std::string sock = tmpPath("log");
    ::unlink(sock.c_str());
    int in[2], out[2];
    ASSERT_EQ(::pipe(in), 0);
    ASSERT_EQ(::pipe(out), 0);
    size_t given = 0;
    std::thread keeper([&] { given = el::keep(in[0], out[1], sock, "xsessiond", 7, 30, 20); ::close(out[1]); });
    say(in[1], "one\ntwo\nthr");
    say(in[1], "ee\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (no syslogd yet: kept)
    const int log = bindLog(sock);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));   // (it's looked for again)
    say(in[1], "after\nno end");
    ::close(in[1]);
    keeper.join();
    const auto got = received(log);
    ASSERT_EQ(got.size(), 3u);
    const char* want[] = {"one", "two", "three"};
    for (size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(got[i].rfind("<29>", 0), 0u) << got[i];
        EXPECT_NE(got[i].find(" xsessiond[7]: "), std::string::npos) << got[i];
        EXPECT_EQ(got[i].substr(got[i].size() - std::strlen(want[i])), want[i]);
    }
    EXPECT_EQ(given, 3u);
    EXPECT_EQ(readAll(out[0]), "after\nno end\n");             // (as daemon -S had them)
    ::close(log), ::close(out[0]), ::close(in[0]);
    ::unlink(sock.c_str());
}

TEST(EarlyLog, WithoutSyslogdTheLinesArePassedOnAfterTheWait) {
    const std::string sock = tmpPath("none");
    ::unlink(sock.c_str());
    int in[2], out[2];
    ASSERT_EQ(::pipe(in), 0);
    ASSERT_EQ(::pipe(out), 0);
    const auto t0 = std::chrono::steady_clock::now();
    std::thread keeper([&] { EXPECT_EQ(el::keep(in[0], out[1], sock, "xsessiond", 7, 1, 20), 0u); ::close(out[1]); });
    say(in[1], "a\nb\n");
    ::close(in[1]);                                                 // (it ended, syslogd never came)
    keeper.join();
    EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(900));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
    EXPECT_EQ(readAll(out[0]), "a\nb\n");
    ::close(out[0]), ::close(in[0]);
}

TEST(EarlyLog, TooManyLinesKeepTheNewestAndSaySo) {
    const std::string sock = tmpPath("many");
    ::unlink(sock.c_str());
    int in[2], out[2];
    ASSERT_EQ(::pipe(in), 0);
    ASSERT_EQ(::pipe(out), 0);
    std::thread keeper([&] { el::keep(in[0], out[1], sock, "x", 1, 30, 20); ::close(out[1]); });
    std::string lots;
    for (size_t i = 0; i < el::kMaxLines + 5; ++i) lots += "line " + std::to_string(i) + "\n";
    lots += std::string(el::kMaxLine + 50, 'y') + "\n";             // (cut, as syslog(3) would)
    std::thread writer([&] { say(in[1], lots); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const int log = bindLog(sock);
    Reader syslogd(log);
    writer.join();
    ::close(in[1]);
    keeper.join();
    const auto got = syslogd.stop();
    ASSERT_EQ(got.size(), el::kMaxLines + 1);
    EXPECT_NE(got.front().find("(6 earlier lines left out"), std::string::npos) << got.front();
    EXPECT_NE(got[1].find(": line 6"), std::string::npos) << got[1];
    EXPECT_EQ(got.back().substr(got.back().find("]: ") + 3), std::string(el::kMaxLine, 'y'));
    ::close(log), ::close(out[0]), ::close(in[0]);
    ::unlink(sock.c_str());
}

TEST(EarlyLog, ASyslogdThatTakesNothingHoldsNothingUpAndLosesNothing) {
    const std::string sock = tmpPath("stuck");
    ::unlink(sock.c_str());
    int in[2], out[2];
    ASSERT_EQ(::pipe(in), 0);
    ASSERT_EQ(::pipe(out), 0);
    std::string kept;
    std::thread drain([&] { kept = readAll(out[0]); });
    std::thread keeper([&] { el::keep(in[0], out[1], sock, "x", 1, 30, 20); ::close(out[1]); });
    const auto t0 = std::chrono::steady_clock::now();
    std::string lots;
    for (int i = 0; i < 500; ++i) lots += "line " + std::to_string(i) + "\n";
    say(in[1], lots);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (kept: no syslogd yet)
    const int log = bindLog(sock);                                  // (up now, never read)
    int small = 4096;
    (void)::setsockopt(log, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    ::close(in[1]);
    keeper.join();
    drain.join();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
    const size_t given = received(log).size();
    EXPECT_GT(given, 0u);
    EXPECT_LT(given, 500u);
    // What syslogd didn't take, in order, to the end: all of it somewhere.
    EXPECT_EQ(kept.rfind("line 499\n"), kept.size() - 9);
    EXPECT_EQ(kept.find("line " + std::to_string(given) + "\n"), 0u) << kept.substr(0, 40);
    ::close(log), ::close(in[0]);
    ::unlink(sock.c_str());
}

TEST(EarlyLog, ASocketLeftFromTheStartBeforeIsNotSyslogd) {
    // cleanvar keeps /var/run/log across starts: there, but nobody reads it.
    const std::string sock = tmpPath("stale");
    const int old = bindLog(sock);
    ::close(old);
    struct stat st{};
    ASSERT_EQ(::stat(sock.c_str(), &st), 0);
    EXPECT_FALSE(el::syslogdUp(sock));
    int in[2], out[2];
    ASSERT_EQ(::pipe(in), 0);
    ASSERT_EQ(::pipe(out), 0);
    std::thread keeper([&] { el::keep(in[0], out[1], sock, "x", 1, 30, 20); ::close(out[1]); });
    say(in[1], "early\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));   // (kept: the old socket refuses)
    const int log = bindLog(sock);                                  // (syslogd binds anew)
    EXPECT_TRUE(el::syslogdUp(sock));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ::close(in[1]);
    keeper.join();
    const auto got = received(log);
    ASSERT_GE(got.size(), 1u);
    EXPECT_NE(got.back().find(": early"), std::string::npos) << got.back();
    EXPECT_EQ(readAll(out[0]), "");
    ::close(log), ::close(out[0]), ::close(in[0]);
    ::unlink(sock.c_str());
}

TEST(EarlyLog, NotAskedForOrSyslogdUpItChangesNothing) {
    ::unsetenv("XSESSIOND_EARLY_LOG");
    struct stat before{}, after{};
    ASSERT_EQ(::fstat(STDERR_FILENO, &before), 0);
    el::start("/nonexistent/log");
    ASSERT_EQ(::fstat(STDERR_FILENO, &after), 0);
    EXPECT_EQ(before.st_ino, after.st_ino);
    const std::string sock = tmpPath("up");
    const int log = bindLog(sock);                                  // (syslogd is up)
    ::setenv("XSESSIOND_EARLY_LOG", "1", 1);
    el::start(sock.c_str());
    ASSERT_EQ(::fstat(STDERR_FILENO, &after), 0);
    EXPECT_EQ(before.st_ino, after.st_ino);
    ::unsetenv("XSESSIOND_EARLY_LOG");
    ::close(log);
    ::unlink(sock.c_str());
}
