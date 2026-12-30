// The sharing file and the listener: what's read, and a connection served by a real xsmbd.
// (XSMBD names the built program; without it the connection test is skipped.)
#include "xserver/share_listener.h"
#include "xserver/smb/smb_client.h"
#include "xserver/smb/ntlm.h"
#include "xserver/mdns_parse.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <poll.h>
#include <thread>

using namespace fbx::xserver;
namespace fs = std::filesystem;

TEST(Sharing, ReadsWhatsRight) {
    const auto c = sharing::parseConfig(
        "owner\t1001\n"
        "share\tPhotos\tro\t/home/anna/Photos\n"
        "share\tWork Files\trw\t/home/anna/Work files\n"
        "share\tphotos\trw\t/home/anna/Other\n"      // (the same name: the first stays)
        "share\tIPC$\tro\t/home/anna\n"              // (Windows' own)
        "share\tBad/Name\tro\t/home/anna\n"
        "share\tRel\tro\thome/anna\n"
        "share\tUp\tro\t/home/anna/../bob\n"
        "share\tMode\trx\t/home/anna\n"
        "nonsense\n");
    EXPECT_EQ(c.owner, 1001u);
    ASSERT_EQ(c.shares.size(), 2u);
    EXPECT_EQ(c.shares[0], (sharing::Shared{"Photos", "/home/anna/Photos", false}));
    EXPECT_EQ(c.shares[1], (sharing::Shared{"Work Files", "/home/anna/Work files", true}));
    EXPECT_TRUE(sharing::on(c));
    EXPECT_EQ(sharing::parseConfig(sharing::configText(c)).shares, c.shares);
    EXPECT_FALSE(sharing::on(sharing::parseConfig("owner\t0\nshare\tA\tro\t/root\n")));   // (never root's)
    EXPECT_FALSE(sharing::on(sharing::parseConfig("owner\t1001\n")));
    EXPECT_FALSE(sharing::on(sharing::parseConfig("")));
}

TEST(Sharing, PasswordsAndNames) {
    EXPECT_EQ(sharing::goodPasswords("anna:0123456789abcdef0123456789ABCDEF\nbob:short\n:0123456789abcdef0123456789abcdef\njunk\n"),
              "anna:0123456789abcdef0123456789ABCDEF\n");
    EXPECT_EQ(sharing::computerName("zenbook.home.lan"), "ZENBOOK");
    EXPECT_EQ(sharing::computerName("a-very-long-computer-name"), "A-VERY-LONG-COM");
    EXPECT_EQ(sharing::computerName(""), "FREEBSDX");
    sharing::Config c{1001, {{"A", "/a", false}, {"B", "/b", true, true}}};
    EXPECT_EQ(sharing::serverArgs(c, "/x/xsmbd", "BOOK", 3, "anna"),
              (std::vector<std::string>{"/x/xsmbd", "--name", "BOOK", "--passwords-fd", "3", "--share", "A", "--folder", "/a",
                                        "--read-only", "--share", "B", "--folder", "/b", "--only", "anna"}));
}

TEST(Sharing, AFolderForItsOwnerAlone) {
    const auto c = sharing::parseConfig("owner\t1001\n"
                                        "share\tMine\trw\t/home/anna/Mine\tmine\n"
                                        "share\tOdd\tro\t/home/anna/Odd\tyours\n"   // (only "mine" is known)
                                        "share\tAll\tro\t/home/anna/All\n");
    ASSERT_EQ(c.shares.size(), 2u);
    EXPECT_TRUE(c.shares[0].mine);
    EXPECT_FALSE(c.shares[1].mine);
    EXPECT_EQ(sharing::configText(c), "owner\t1001\nshare\tMine\trw\t/home/anna/Mine\tmine\nshare\tAll\tro\t/home/anna/All\n");
    EXPECT_EQ(sharing::parseConfig(sharing::configText(c)).shares, c.shares);
    EXPECT_TRUE(sharing::readShares("share\tMine\trw\t/home/anna/Mine\tmine\n"));
    EXPECT_FALSE(sharing::readShares("share\tOdd\tro\t/home/anna/Odd\tyours\n"));
}

TEST(Sharing, AFolderForSomeChosenPeople) {
    const auto c = sharing::parseConfig("owner\t1001\n"
                                        "share\tTeam\trw\t/home/anna/Team\tonly:bob,cara\n"
                                        "share\tTwice\tro\t/home/anna/T\tonly:bob,bob\n"     // (one twice)
                                        "share\tEmpty\tro\t/home/anna/E\tonly:\n"
                                        "share\tBad\tro\t/home/anna/B\tonly:bob,1x\n"         // (not a login)
                                        "share\tComma\tro\t/home/anna/C\tonly:bob,\n");
    ASSERT_EQ(c.shares.size(), 1u);
    EXPECT_TRUE(c.shares[0].mine);
    EXPECT_EQ(c.shares[0].people, (std::vector<std::string>{"bob", "cara"}));
    EXPECT_EQ(sharing::configText(c), "owner\t1001\nshare\tTeam\trw\t/home/anna/Team\tonly:bob,cara\n");
    EXPECT_EQ(sharing::parseConfig(sharing::configText(c)).shares, c.shares);
    EXPECT_FALSE(sharing::readShares("share\tBad\tro\t/home/anna/B\tonly:bob,1x\n"));
    std::string many = "only:";
    for (int i = 0; i <= 11; ++i) many += (i ? ",p" : "p") + std::to_string(i);
    EXPECT_FALSE(sharing::readShares("share\tMany\tro\t/home/anna/M\t" + many + "\n"));   // (12: one too many)

    // The owner, then each of them (the owner named among them isn't said twice).
    auto two = sharing::parseConfig("share\tTeam\tro\t/home/anna/Team\tonly:bob,anna\n");
    const auto a = sharing::serverArgs(two, "/x/xsmbd", "OSX", 3, "anna");
    EXPECT_EQ(a, (std::vector<std::string>{"/x/xsmbd", "--name", "OSX", "--passwords-fd", "3", "--share", "Team", "--folder", "/home/anna/Team",
                                           "--read-only", "--only", "anna", "--only", "bob"}));
}

TEST(Sharing, AFolderForGuestsToo) {
    const auto c = sharing::parseConfig("share\tMenu\tro\t/home/anna/Menu\tguest\n"
                                        "share\tWide\trw\t/home/anna/Wide\tguest\n");   // (writable: left out)
    ASSERT_EQ(c.shares.size(), 1u);
    EXPECT_TRUE(c.shares[0].guest);
    EXPECT_FALSE(c.shares[0].mine);
    EXPECT_EQ(sharing::sharesText(c.shares), "share\tMenu\tro\t/home/anna/Menu\tguest\n");
    EXPECT_FALSE(sharing::readShares("share\tWide\trw\t/home/anna/Wide\tguest\n"));
    const auto a = sharing::serverArgs(c, "/x/xsmbd", "OSX", 3, "anna");
    EXPECT_EQ(a, (std::vector<std::string>{"/x/xsmbd", "--name", "OSX", "--passwords-fd", "3", "--share", "Menu", "--folder", "/home/anna/Menu",
                                           "--read-only", "--guest"}));
}

TEST(Sharing, PasswordLines) {
    const std::string h1(32, 'a'), h2(32, 'b');
    std::string f = sharing::withPassword("", "anna", h1);
    EXPECT_EQ(f, "anna:" + h1 + "\n");
    f = sharing::withPassword(f, "bob", h2);
    EXPECT_TRUE(sharing::hasPassword(f, "anna"));
    EXPECT_TRUE(sharing::hasPassword(f, "bob"));
    EXPECT_FALSE(sharing::hasPassword(f, "ann"));
    f = sharing::withPassword(f, "anna", h2);   // (a new one in place of the old)
    EXPECT_EQ(f, "bob:" + h2 + "\nanna:" + h2 + "\n");
    f = sharing::withPassword(f, "bob", "");    // (taken away)
    EXPECT_EQ(f, "anna:" + h2 + "\n");
    EXPECT_FALSE(sharing::hasPassword(f, "bob"));
    EXPECT_EQ(sharing::withPassword(f, "eve", "nothex"), f);
    const uint8_t b[2] = {0x0f, 0xa0};
    EXPECT_EQ(sharing::hexOf(b, 2), "0fa0");
}

TEST(Sharing, WhatMayBeShared) {
    EXPECT_TRUE(sharing::shareablePath("/home/anna/Photos", "/home/anna"));
    EXPECT_TRUE(sharing::shareablePath("/home/anna/Photos/2026 Trip", "/home/anna/"));
    EXPECT_FALSE(sharing::shareablePath("/home/anna", "/home/anna"));          // (the whole home)
    EXPECT_FALSE(sharing::shareablePath("/home/annabel/Photos", "/home/anna"));
    EXPECT_FALSE(sharing::shareablePath("/home/anna/.ssh", "/home/anna"));
    EXPECT_FALSE(sharing::shareablePath("/home/anna/Work/.git", "/home/anna"));
    EXPECT_FALSE(sharing::shareablePath("/home/anna/../bob/Photos", "/home/anna"));
    EXPECT_FALSE(sharing::shareablePath("/home/anna//Photos", "/home/anna"));
    EXPECT_FALSE(sharing::shareablePath("/etc", "/home/anna"));

    const auto two = sharing::readShares("share\tPhotos\tro\t/home/anna/Photos\nshare\tWork\trw\t/home/anna/Work\n");
    ASSERT_TRUE(two);
    EXPECT_EQ(two->size(), 2u);
    EXPECT_EQ(sharing::sharesText(*two), "share\tPhotos\tro\t/home/anna/Photos\nshare\tWork\trw\t/home/anna/Work\n");
    EXPECT_FALSE(sharing::readShares("share\tPhotos\tro\t/home/anna/Photos\nowner\t0\n"));   // (no owner of its own)
    EXPECT_FALSE(sharing::readShares("share\tBad/Name\tro\t/home/anna/Photos\n"));
    EXPECT_FALSE(sharing::readShares("share\t" + std::string(48, 'n') + "\tro\t/home/anna/P\n"));
    EXPECT_TRUE(sharing::readShares("")->empty());

    sharing::Config now{1001, {{"Photos", "/home/anna/Photos", false}}}, out;
    EXPECT_EQ(sharing::changeFor(now, 1002, *two, out), EBUSY);       // (someone else's are shared)
    EXPECT_EQ(sharing::changeFor(now, 1001, *two, out), 0);
    EXPECT_EQ(out.owner, 1001u);
    EXPECT_EQ(sharing::changeFor(now, 1001, {}, out), 0);
    EXPECT_FALSE(sharing::on(out));
    EXPECT_EQ(sharing::changeFor(sharing::Config{}, 1002, *two, out), 0);
    EXPECT_EQ(out.owner, 1002u);
    EXPECT_EQ(sharing::changeFor(sharing::Config{}, 0, *two, out), EPERM);
}

TEST(Sharing, AnAddressGuessingIsRefused) {
    // A stand-in for xsmbd that ends each connection as if for wrong passwords (exit 3).
    if (::getuid() == 0) GTEST_SKIP() << "run as root";
    char t[] = "/tmp/sharetestXXXXXX";
    const fs::path root = ::mkdtemp(t);
    fs::create_directories(root / "photos");
    std::ofstream(root / "guesser") << "#!/bin/sh\nexit 3\n";
    fs::permissions(root / "guesser", fs::perms::owner_all);
    std::ofstream(root / "sharing") << "owner\t" << ::getuid() << "\nshare\tPhotos\tro\t" << (root / "photos").string() << "\n";
    std::ofstream(root / "passwords") << "anna:00000000000000000000000000000000\n";
    fs::permissions(root / "passwords", fs::perms::owner_read | fs::perms::owner_write);
    sharing::Listener::Paths p;
    p.sharing = root / "sharing";
    p.passwords = root / "passwords";
    p.server = root / "guesser";
    p.announcer = "";
    p.port = static_cast<uint16_t>(20000 + (::getpid() + 7) % 20000);
    p.loopback = true;
    sharing::Listener l(p);
    ASSERT_EQ(l.reload(), 0);
    ASSERT_FALSE(l.fds().empty());
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(p.port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // Each one: connected, taken, its server ended and counted. Five, then the sixth is closed
    // at once by the listener (no server started for it).
    const auto once = [&] {
        const int c = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        EXPECT_EQ(::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
        for (int i = 0; i < 100; ++i) {
            std::vector<pollfd> fds;
            for (const int fd : l.fds()) fds.push_back({fd, POLLIN, 0});
            if (::poll(fds.data(), fds.size(), 20) > 0) {
                for (const auto& f : fds) if (f.revents & POLLIN) l.accept(f.fd);
                break;
            }
        }
        const size_t started = l.running();
        for (int i = 0; i < 100 && l.running(); ++i) { l.reap(); ::usleep(10000); }
        ::close(c);
        return started;
    };
    for (int i = 0; i < 5; ++i) EXPECT_EQ(once(), 1u) << i;
    EXPECT_TRUE(l.refused("127.0.0.1"));
    EXPECT_EQ(once(), 0u);                       // (refused: no server for it)
    EXPECT_FALSE(l.refused("127.0.0.2"));        // (another address isn't)
    fs::remove_all(root);
}

TEST(Sharing, AConnectionIsServed) {
    const char* server = std::getenv("XSMBD");
    if (!server) GTEST_SKIP() << "XSMBD not set";
    // (Root's own folders are never shared, so as root there's nothing to listen for: CI runs so.)
    if (::getuid() == 0) GTEST_SKIP() << "run as root";
    char t[] = "/tmp/sharetestXXXXXX";
    const fs::path root = ::mkdtemp(t);
    fs::create_directories(root / "photos");
    fs::create_directories(root / "work");
    std::ofstream(root / "photos/cat.txt") << "a cat";
    std::ofstream(root / "sharing") << "owner\t" << ::getuid() << "\n"
                                    << "share\tPhotos\tro\t" << (root / "photos").string() << "\tguest\n"
                                    << "share\tWork\trw\t" << (root / "work").string() << "\n";
    {
        const auto k = smb::ntHash("right horse");
        std::ofstream pw(root / "passwords");
        pw << "anna:";
        for (const auto b : k) { char h[3]; std::snprintf(h, 3, "%02x", b); pw << h; }
        pw << "\n";
    }
    sharing::Listener::Paths p;
    p.sharing = root / "sharing";
    p.passwords = root / "passwords";
    p.server = server;
    p.port = static_cast<uint16_t>(20000 + ::getpid() % 20000);
    p.loopback = true;
    // (And announced, by the built xannounce if there's one: on 127.0.0.1 alone, ports of its own.)
    const char* announcer = std::getenv("XANNOUNCE");
    p.announcer = announcer ? announcer : "";
    p.mdns_port = static_cast<uint16_t>(p.port + 1);
    p.wsd_port = static_cast<uint16_t>(p.port + 2);
    p.http_port = static_cast<uint16_t>(p.port + 3);
    p.llmnr_port = static_cast<uint16_t>(p.port + 4);
    p.netbios_port = static_cast<uint16_t>(p.port + 5);
    sharing::Listener l(p);
    ASSERT_EQ(l.reload(), 0);
    ASSERT_FALSE(l.fds().empty());
    if (announcer) {
        EXPECT_TRUE(l.announced());
        const int u = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sockaddr_in m{};
        m.sin_family = AF_INET;
        m.sin_port = htons(p.mdns_port);
        m.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const auto q = mdns::buildQuery({"_smb._tcp.local"}, 3);
        std::vector<mdns::Instance> found;
        for (int i = 0; i < 40 && found.empty(); ++i) {
            ::sendto(u, q.data(), q.size(), 0, reinterpret_cast<sockaddr*>(&m), sizeof m);
            pollfd w{u, POLLIN, 0};
            uint8_t buf[2048];
            if (::poll(&w, 1, 100) == 1)
                if (const ssize_t n = ::recv(u, buf, sizeof buf, 0); n > 0)
                    found = mdns::instances(mdns::parseResponse(buf, static_cast<size_t>(n)), {"_smb._tcp.local"});
        }
        ::close(u);
        ASSERT_EQ(found.size(), 1u);
        EXPECT_EQ(found[0].port, p.port);
    }

    // The listener's side, as xsessiond's loop does it.
    std::atomic<bool> done{false};
    // (Stopped and joined however the test ends: a failed ASSERT returns from here, and a thread
    // still running then aborts the program, leaving its announcer behind.)
    struct Joined { std::atomic<bool>& done; std::thread& t; ~Joined() { done = true; if (t.joinable()) t.join(); } };
    std::thread loop;
    Joined joined{done, loop};
    loop = std::thread([&] {
        while (!done) {
            std::vector<pollfd> fds;
            for (const int fd : l.fds()) fds.push_back({fd, POLLIN, 0});
            if (::poll(fds.data(), fds.size(), 50) > 0)
                for (const auto& f : fds) if (f.revents & POLLIN) l.accept(f.fd);
            l.reap();
        }
    });

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(p.port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    {
        smb::Client c(fd, 10000);
        ASSERT_EQ(c.signIn("BOOK", "anna", "right horse"), 0);
        std::vector<std::string> names;
        ASSERT_EQ(c.shares(names), 0);
        EXPECT_EQ(names, (std::vector<std::string>{"Photos", "Work"}));
        ASSERT_EQ(c.share("Photos"), 0);
        std::string got;
        ASSERT_EQ(c.download("cat.txt", [&](const uint8_t* b, size_t n) { got.append(reinterpret_cast<const char*>(b), n); return true; }), 0);
        EXPECT_EQ(got, "a cat");
        EXPECT_EQ(c.makeFolder("no"), EACCES);   // (read only)
        ASSERT_EQ(c.share("Work"), 0);
        EXPECT_EQ(c.makeFolder("yes"), 0);
    }
    ::close(fd);
    // A guest (no account, no password): Photos alone, read only; Work isn't theirs.
    const int gfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_EQ(::connect(gfd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    {
        smb::Client c(gfd, 10000);
        ASSERT_EQ(c.signIn("BOOK", "", ""), 0);
        EXPECT_TRUE(c.guest());
        std::vector<std::string> names;
        ASSERT_EQ(c.shares(names), 0);
        EXPECT_EQ(names, std::vector<std::string>{"Photos"});
        EXPECT_NE(c.share("Work"), 0);
        ASSERT_EQ(c.share("Photos"), 0);
        std::string got;
        ASSERT_EQ(c.download("cat.txt", [&](const uint8_t* b, size_t n) { got.append(reinterpret_cast<const char*>(b), n); return true; }), 0);
        EXPECT_EQ(got, "a cat");
        EXPECT_NE(c.makeFolder("guests"), 0);
    }
    ::close(gfd);
    EXPECT_FALSE(fs::exists(root / "photos/guests"));
    EXPECT_TRUE(fs::is_directory(root / "work/yes"));
    EXPECT_FALSE(fs::exists(root / "photos/no"));

    // Nothing shared any more: no listening, and a new connection is refused.
    std::ofstream(root / "sharing") << "owner\t" << ::getuid() << "\n";
    done = true;
    if (loop.joinable()) loop.join();
    ASSERT_EQ(l.reload(), 0);
    EXPECT_TRUE(l.fds().empty());
    EXPECT_FALSE(l.announced());
    const int again = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    EXPECT_NE(::connect(again, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    ::close(again);
    for (int i = 0; i < 100 && l.running(); ++i) { l.reap(); ::usleep(20000); }
    EXPECT_EQ(l.running(), 0u);
    fs::remove_all(root);
}
