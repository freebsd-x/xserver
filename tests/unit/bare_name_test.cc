// Bare-name lookup (bare_name.h) against xannounce on loopback: by LLMNR, and by NetBIOS alone.
#include "xserver/bare_name.h"

#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>

#include <cstdlib>
#include <cstring>
#include <thread>

using namespace fbx::xserver;

namespace {
uint16_t freePort() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    uint16_t port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0) port = ntohs(a.sin_port);
    ::close(fd);
    return port;
}
sockaddr_in loop(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
}  // namespace

TEST(BareName, WhatIsAsked) {
    EXPECT_TRUE(bare::isBare("NAS"));
    EXPECT_TRUE(bare::isBare("DESKTOP-AB12CD3"));
    EXPECT_FALSE(bare::isBare("nas.local"));
    EXPECT_FALSE(bare::isBare("192.168.0.7"));
    EXPECT_FALSE(bare::isBare("a-name-too-long-1"));
    EXPECT_FALSE(bare::isBare(""));
}

TEST(BareName, FoundByLlmnrThenNetbios) {
    const char* x = std::getenv("XANNOUNCE");
    if (!x) GTEST_SKIP() << "XANNOUNCE not set";
    const uint16_t m = freePort(), w = freePort(), h = freePort(), l = freePort(), n = freePort(), dead = freePort();
    ASSERT_TRUE(m && w && h && l && n && dead);
    const std::string ms = std::to_string(m), ws = std::to_string(w), hs = std::to_string(h), ls = std::to_string(l), ns = std::to_string(n);
    const pid_t pid = ::fork();
    if (pid == 0) {
        const char* argv[] = {x, "--name", "TESTNAS", "--host", "testnas", "--mdns-port", ms.c_str(), "--wsd-port", ws.c_str(), "--http-port", hs.c_str(),
                              "--llmnr-port", ls.c_str(), "--netbios-port", ns.c_str(), "--loopback", nullptr};
        ::execv(x, const_cast<char* const*>(argv));
        ::_exit(127);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    bare::Where where{loop(l), loop(n), 1000};
    auto got = bare::lookup("testnas", where);
    ASSERT_TRUE(got);
    EXPECT_EQ(got->sin_addr.s_addr, htonl(INADDR_LOOPBACK));
    where.llmnr = loop(dead);                                       // (nobody answers LLMNR: NetBIOS does)
    where.wait_ms = 300;
    got = bare::lookup("TESTNAS", where);
    ASSERT_TRUE(got);
    EXPECT_EQ(got->sin_addr.s_addr, htonl(INADDR_LOOPBACK));
    EXPECT_FALSE(bare::lookup("other", where));
    ::kill(pid, SIGTERM);
    int st = 0;
    ::waitpid(pid, &st, 0);
}
