// A desktop's socket is never taken from it (socket_claim.h).

#include "xserver/socket_claim.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <string>

using namespace fbx::xserver;
using socketclaim::State;

namespace {

struct Folder : ::testing::Test {
    std::string at;
    void SetUp() override { char t[] = "/tmp/socket-claim.XXXXXX"; at = ::mkdtemp(t); }
    void TearDown() override { (void)std::system(("rm -rf '" + at + "'").c_str()); }
    int listening(const std::string& path, int type = SOCK_SEQPACKET, bool listen = true) {
        const int s = ::socket(AF_UNIX, type, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
        EXPECT_EQ(::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)), 0);
        if (listen) EXPECT_EQ(::listen(s, 5), 0);
        return s;
    }
};

TEST_F(Folder, NothingThereMayBeMade) {
    EXPECT_EQ(socketclaim::stateOf((at + "/x.sock").c_str()), State::Absent);
}

TEST_F(Folder, OneThatAnswersIsLeftAlone) {
    const std::string p = at + "/x.sock";
    const int s = listening(p);
    EXPECT_EQ(socketclaim::stateOf(p.c_str()), State::Live);
    ::close(s);
}

TEST_F(Folder, AStreamSocketSomethingListensOnIsLeftAlone) {
    const std::string p = at + "/x.sock";
    const int s = listening(p, SOCK_STREAM);
    EXPECT_EQ(socketclaim::stateOf(p.c_str()), State::Live);   // (the wrong kind, but somebody's)
    ::close(s);
}

TEST_F(Folder, OneNobodyListensOnMayGo) {
    const std::string p = at + "/x.sock";
    ::close(listening(p));                                      // (it ended without tidying)
    EXPECT_EQ(socketclaim::stateOf(p.c_str()), State::Stale);
}

TEST_F(Folder, AFileOrALinkIsNeverASocket) {
    const std::string f = at + "/file", l = at + "/link";
    ::close(::open(f.c_str(), O_CREAT | O_WRONLY, 0600));
    EXPECT_EQ(socketclaim::stateOf(f.c_str()), State::NotASocket);
    ASSERT_EQ(::symlink("/tmp", l.c_str()), 0);
    EXPECT_EQ(socketclaim::stateOf(l.c_str()), State::NotASocket);
}

TEST_F(Folder, OnlyTheOneMadeIsRemovedAtTheEnd) {
    const std::string p = at + "/x.sock";
    const int s = listening(p);
    const auto mine = socketclaim::identify(p.c_str());
    EXPECT_TRUE(socketclaim::stillMine(p.c_str(), mine));
    // Another's is put in its place while ours is still open, as it would be.
    ::unlink(p.c_str());
    const int other = listening(p);
    EXPECT_FALSE(socketclaim::stillMine(p.c_str(), mine));
    ::close(other);
    ::close(s);
    // And after ours is closed: the next made may get the same number, a moment later.
    ::unlink(p.c_str());
    ::usleep(20000);
    const int later = listening(p);
    EXPECT_FALSE(socketclaim::stillMine(p.c_str(), mine));
    ::close(later);
    EXPECT_FALSE(socketclaim::stillMine(p.c_str(), {}));
}

}  // namespace
