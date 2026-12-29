// xlogd: every line timed, colours out, what a program wrote just before it
// ended still in the file, the last sessions kept, and a session held to its
// size without losing its newest lines. FBX_XLOGD_TOOL is the built xlogd.
#include "xserver/xlogd.h"
#include "shared/event_log.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace xl = fbx::xserver::xlogd;

namespace {
const std::string g_tool = [] { const char* t = std::getenv("FBX_XLOGD_TOOL"); return std::string(t ? t : ""); }();

std::string read(const std::string& f) {
    std::stringstream s;
    s << std::ifstream(f).rdbuf();
    return s.str();
}
bool exists(const std::string& f) { struct stat st{}; return ::stat(f.c_str(), &st) == 0; }
int run(const std::string& input, const std::string& args) {
    return std::system(("printf '" + input + "' | " + g_tool + " " + args).c_str());
}

struct Dir {
    char path[64] = "/tmp/xlogd-test.XXXXXX";
    Dir() { (void)::mkdtemp(path); }
    ~Dir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    std::string operator/(const std::string& f) const { return std::string(path) + "/" + f; }
};
}  // namespace

TEST(XLogD, ColoursAreTakenOut) {
    EXPECT_EQ("[xshell] [INFO] Started", xl::plain("\033[32m[xshell] [INFO] Started\033[0m"));
    EXPECT_EQ("a b", xl::plain("a\033[1;31m b\r"));
    EXPECT_EQ("no colour", xl::plain("no colour"));
}

TEST(XLogD, ALineGetsItsTimeInFront) {
    std::tm tm{};
    tm.tm_year = 126; tm.tm_mon = 11; tm.tm_mday = 20; tm.tm_hour = 3; tm.tm_min = 10; tm.tm_sec = 7;
    tm.tm_isdst = -1;
    const std::time_t t = std::mktime(&tm);
    EXPECT_EQ("03:10:07.045 [Idle] Woken by a key\n", xl::stamped("[Idle] Woken by a key", t, 45));
    EXPECT_EQ("=== 2026-12-20 (log started) ===\n", xl::dayLine(t, true));
    EXPECT_EQ("=== 2026-12-20 ===\n", xl::dayLine(t, false));
}

TEST(XLogD, EveryLineIsTimedAndTheLastIsKept) {
    ASSERT_FALSE(g_tool.empty()) << "FBX_XLOGD_TOOL: the built xlogd";
    Dir d;
    const std::string log = d / "freebsdx.log";
    std::ofstream(log) << "earlier on\n";
    // The last line has no newline: a program that ended mid-line.
    ASSERT_EQ(0, run("one\\n\\033[33mtwo\\033[0m\\nlast words", log));
    const std::regex want(
        "earlier on\n"
        "=== [0-9]{4}-[0-9]{2}-[0-9]{2} \\(log started\\) ===\n"
        "[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3} one\n"
        "[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3} two\n"
        "[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3} last words\n");
    EXPECT_TRUE(std::regex_match(read(log), want)) << read(log);
    ASSERT_EQ(0, run("fresh\\n", "-t " + log));                       // -t: a new file
    EXPECT_EQ(std::string::npos, read(log).find("earlier on")) << read(log);
    EXPECT_NE(std::string::npos, read(log).find(" fresh\n")) << read(log);
}

// A session is asked to end all of it at once: what the desktop says as it closes is kept.
TEST(XLogD, AskedToEndItWritesTheLastLinesFirst) {
    if (g_tool.empty()) GTEST_SKIP();
    Dir d;
    const std::string log = d / "s.log";
    EXPECT_EQ(0, std::system(("mkfifo " + (d / "in") + " && { " + g_tool + " " + log + " < " + (d / "in") + " & p=$!; exec 3> " + (d / "in") +
                              "; echo first >&3; sleep 0.3; kill -TERM $p; sleep 0.2; echo 'the console is back' >&3; exec 3>&-; wait $p; }").c_str()));
    EXPECT_NE(std::string::npos, read(log).find("first\n"));
    EXPECT_NE(std::string::npos, read(log).find("the console is back\n")) << read(log);
}

TEST(XLogD, NobodyElseReadsIt) {
    ASSERT_FALSE(g_tool.empty());
    Dir d;
    const std::string log = d / "freebsdx.log";
    std::ofstream(log) << "from before\n";
    ASSERT_EQ(0, ::chmod(log.c_str(), 0644));
    const auto mode = [](const std::string& f) {
        struct stat st{};
        return ::stat(f.c_str(), &st) == 0 ? st.st_mode & 0777 : 0u;
    };
    ASSERT_EQ(0, run("now\\n", "-k 5 " + log));
    EXPECT_EQ(0600u, mode(log));
    EXPECT_EQ(0600u, mode(xl::kept(log, 1)));       // the one that was open to others
    ASSERT_EQ(0, ::chmod(log.c_str(), 0644));
    ASSERT_EQ(0, run("more\\n", log));              // and one that's added to
    EXPECT_EQ(0600u, mode(log));
}

TEST(XLogD, TheLastSessionsAreKept) {
    ASSERT_FALSE(g_tool.empty());
    Dir d;
    const std::string log = d / "freebsdx.log";
    for (int i = 1; i <= 7; ++i) ASSERT_EQ(0, run("session " + std::to_string(i) + "\\n", "-k 5 " + log));
    EXPECT_NE(std::string::npos, read(log).find(" session 7\n"));
    for (int k = 1; k <= 5; ++k)
        EXPECT_NE(std::string::npos, read(xl::kept(log, k)).find(" session " + std::to_string(7 - k) + "\n")) << k;
    EXPECT_FALSE(exists(xl::kept(log, 6)));                            // sessions 1 and 2 let go
}

TEST(XLogD, ASessionPastItsSizeKeepsItsNewestLines) {
    ASSERT_FALSE(g_tool.empty());
    Dir d;
    const std::string log = d / "freebsdx.log";
    // 1 MB limit; about 1.3 MB of lines, then the one that matters.
    const std::string cmd = "(i=0; while [ $i -lt 20000 ]; do echo \"line $i of padding padding padding padding\"; i=$((i+1)); done; "
                            "echo 'the last words') | " + g_tool + " -m 1 " + log;
    ASSERT_EQ(0, std::system(cmd.c_str()));
    const std::string now = read(log), before = read(xl::earlier(log));
    EXPECT_NE(std::string::npos, now.find(" the last words\n"));
    EXPECT_NE(std::string::npos, now.find("(continued: what came before is in"));
    EXPECT_NE(std::string::npos, before.find(" line 0 of padding"));
    struct stat st{};
    ASSERT_EQ(0, ::stat(xl::earlier(log).c_str(), &st));
    EXPECT_LT(st.st_size, 1024 * 1024 + 4096);
}

// The moments that matter, one form to search by (xlog --events).
TEST(Events, OneFormAtALevel) {
    EXPECT_EQ("[event] Screen locked (Super+L)", fbx::event::line(fbx::event::Level::Info, "Screen locked (Super+L)"));
    EXPECT_EQ("[event] [WARN] Unlock refused: wrong password",
              fbx::event::line(fbx::event::Level::Warn, "Unlock refused: wrong password"));
    EXPECT_EQ("[event] [ERROR] The GPU stopped", fbx::event::line(fbx::event::Level::Error, "The GPU stopped"));
}

// Said from many threads at once, each line stays whole; what std::cout held
// before an event comes before it.
TEST(Events, WholeLinesFromManyThreadsAndInOrder) {
    Dir d;
    const std::string out = d / "out";
    std::cout.flush();
    std::fflush(stdout);
    const int saved = ::dup(STDOUT_FILENO);
    const int fd = ::open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(STDOUT_FILENO, ::dup2(fd, STDOUT_FILENO));
    ::close(fd);
    std::cout << "said before\n";   // (no flush: the event must write it first)
    fbx::event::info("first");
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([t] {
            for (int i = 0; i < 200; ++i)
                fbx::event::warn("thread " + std::to_string(t) + " says " + std::to_string(i) + " " + std::string(100, 'x'));
        });
    for (auto& t : ts) t.join();
    std::fflush(stdout);
    ::dup2(saved, STDOUT_FILENO);
    ::close(saved);

    std::istringstream in(read(out));
    std::string l;
    ASSERT_TRUE(std::getline(in, l));
    EXPECT_EQ("said before", l);
    ASSERT_TRUE(std::getline(in, l));
    EXPECT_EQ("[event] first", l);
    const std::regex whole("\\[event\\] \\[WARN\\] thread [0-7] says [0-9]+ x{100}");
    int n = 0;
    while (std::getline(in, l)) { EXPECT_TRUE(std::regex_match(l, whole)) << l; ++n; }
    EXPECT_EQ(8 * 200, n);
}
