// The compositor asks the kernel whether a client is sandboxed
// (peer::inCapabilityMode), instead of believing the client's own message.
#include <gtest/gtest.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <sys/un.h>
#include <sys/capsicum.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "xserver/peer_identity.h"

using namespace fbx::xserver;

namespace {
// A child connected to the parent over a listening socket (the peer's
// credentials are taken at connect, so they are the child's), in capability
// mode or not, waiting until the parent closes its end. Returns the parent's
// end of the connection; *child is the pid.
int peerChild(bool sandbox, pid_t* child) {
    char dir[] = "/tmp/peer-sandbox-XXXXXX";
    if (!::mkdtemp(dir)) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/s", dir);
    const int lfd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0 || ::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(lfd, 1) != 0)
        return -1;
    const pid_t p = ::fork();
    if (p == 0) {
        const int c = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (c < 0 || ::connect(c, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) ::_exit(3);
        if (sandbox && ::cap_enter() != 0) ::_exit(2);
        char ready = 'r';
        (void)::write(c, &ready, 1);
        char x;
        (void)::read(c, &x, 1);   // until the parent closes its end
        ::_exit(0);
    }
    const int fd = ::accept(lfd, nullptr, nullptr);
    ::close(lfd);
    ::unlink(addr.sun_path);
    ::rmdir(dir);
    char ready = 0;
    if (fd < 0 || ::read(fd, &ready, 1) != 1) return -1;   // the child is in (or out of) the sandbox now
    *child = p;
    return fd;
}

void reap(int fd, pid_t p) {
    ::close(fd);
    int st = 0;
    ::waitpid(p, &st, 0);
}
}  // namespace

TEST(PeerSandbox, KernelSaysASandboxedPeerIs) {
    pid_t p = 0;
    const int fd = peerChild(true, &p);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(peer::pid(fd), p);
    EXPECT_TRUE(peer::inCapabilityMode(fd));
    reap(fd, p);
}

TEST(PeerSandbox, AnUnsandboxedPeerIsNot) {
    pid_t p = 0;
    const int fd = peerChild(false, &p);
    ASSERT_GE(fd, 0);
    EXPECT_FALSE(peer::inCapabilityMode(fd));
    reap(fd, p);
}

TEST(PeerSandbox, NoPeerIsNotSandboxed) {
    EXPECT_FALSE(peer::inCapabilityMode(-1));
}
