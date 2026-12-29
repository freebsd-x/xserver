// The compositor's posix_spawn helper: environment overrides, output
// redirection and a new process group reach the child.

#include "xserver/end_later.h"
#include "xserver/spawn_util.h"
#include <gtest/gtest.h>

#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include <sys/wait.h>

using namespace fbx::xserver;

namespace {
std::string slurp(const std::string& p) {
    std::ifstream f(p);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
int waitExit(pid_t pid) {
    int st = 0;
    if (::waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
}  // namespace

TEST(SpawnUtil, FirstExecutablePicksTheFirstThatExists) {
    EXPECT_EQ(spawn::firstExecutable({"/nonexistent/x", "/bin/sh", "/usr/bin/env"}), "/bin/sh");
    EXPECT_EQ(spawn::firstExecutable({"/nonexistent/x"}), "");
}

TEST(SpawnUtil, EnvOverridesAndOutputRedirect) {
    ::setenv("SPAWN_UTIL_KEEP", "kept", 1);
    ::setenv("SPAWN_UTIL_OVERRIDE", "old", 1);
    char tmpl[] = "/tmp/spawn_util_test.XXXXXX";
    int fd = ::mkstemp(tmpl);
    ASSERT_GE(fd, 0);
    ::close(fd);
    pid_t pid = spawn::start("/bin/sh", "sh",
                             {"-c", "echo \"$SPAWN_UTIL_KEEP $SPAWN_UTIL_OVERRIDE $SPAWN_UTIL_NEW\"; echo err >&2"},
                             {.env = {{"SPAWN_UTIL_OVERRIDE", "new"}, {"SPAWN_UTIL_NEW", "added"}},
                              .stdout_path = tmpl});
    ASSERT_GT(pid, 0);
    EXPECT_EQ(waitExit(pid), 0);
    EXPECT_EQ(slurp(tmpl), "kept new added\nerr\n");   // stderr follows stdout
    ::unlink(tmpl);
}

TEST(SpawnUtil, NewProcessGroup) {
    pid_t pid = spawn::start("/bin/sh", "sh", {"-c", "sleep 0.3"}, {.new_group = true});
    ASSERT_GT(pid, 0);
    EXPECT_EQ(::getpgid(pid), pid);   // leads its own group
    EXPECT_EQ(waitExit(pid), 0);
}

TEST(SpawnUtil, MissingProgramFails) {
    EXPECT_EQ(spawn::start("", "x", {}), -1);
    EXPECT_EQ(spawn::start("/nonexistent/program", "x", {}), -1);
}

// Only 0-2 (and what's put at 3 and 4) reach the child: an fd of the compositor's
// without close-on-exec (its xsessiond connection was one) kept xsessiond's seat
// taken after the compositor had gone, while a child lived on.
TEST(SpawnUtil, NoOtherFdReachesTheChild) {
    int p[2];
    ASSERT_EQ(::pipe(p), 0);                       // (no close-on-exec)
    const int leak = ::fcntl(p[1], F_DUPFD, 7);    // a high one too
    ASSERT_GE(leak, 7);
    const std::string probe = "for n in 3 4 " + std::to_string(p[0]) + " " + std::to_string(p[1]) + " " +
                              std::to_string(leak) + "; do if { true >&$n; } 2>/dev/null; then exit $n; fi; done; exit 0";
    pid_t pid = spawn::start("/bin/sh", "sh", {"-c", probe});
    ASSERT_GT(pid, 0);
    EXPECT_EQ(waitExit(pid), 0);                   // (the fd it found open, if any)

    // What's put at 3 and 4 is kept; the rest still goes.
    const std::string kept = "{ true >&3; } 2>/dev/null || exit 3; { true >&4; } 2>/dev/null || exit 4; "
                             "if { true >&" + std::to_string(leak) + "; } 2>/dev/null; then exit 9; fi; exit 0";
    pid = spawn::start("/bin/sh", "sh", {"-c", kept}, {.third_fd = p[1], .fourth_fd = p[1]});
    ASSERT_GT(pid, 0);
    EXPECT_EQ(waitExit(pid), 0);
    ::close(p[0]);
    ::close(p[1]);
    ::close(leak);
}

// Ended without a wait, and none left among the processes: one that ends when it's asked, one
// that won't, one that had ended already.
TEST(EndLater, SeenOff) {
    const pid_t good = spawn::start("/bin/sh", "sh", {"-c", "sleep 30"});
    const pid_t deaf = spawn::start("/bin/sh", "sh", {"-c", "trap '' TERM; while :; do sleep 0.05; done"});
    const pid_t gone = spawn::start("/bin/sh", "sh", {"-c", "exit 0"});
    ASSERT_GT(good, 0);
    ASSERT_GT(deaf, 0);
    ASSERT_GT(gone, 0);
    ::usleep(300'000);   // (its trap set, and the last one's end)
    const auto from = std::chrono::steady_clock::now();
    for (const pid_t pid : {good, deaf, gone, pid_t{-1}}) spawn::endLater(pid, std::chrono::milliseconds(300));
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::milliseconds(200));
    for (const pid_t pid : {good, deaf, gone}) {
        for (int i = 0; i < 300 && ::kill(pid, 0) == 0; ++i) ::usleep(10'000);   // (a finished one still listed counts)
        EXPECT_NE(::kill(pid, 0), 0) << pid;
    }
}
