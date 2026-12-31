// Our SMB server, spoken to by our own client over a socket pair: signing in, the share list,
// files in and out, and the walls (wrong password, read-only, paths and links that would leave
// the folder).
#include "xserver/smb/smb_server.h"
#include "xserver/smb/smb_client.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <filesystem>
#include <fstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace fbx::xserver::smb;
namespace fs = std::filesystem;

namespace {

struct Folder {
    fs::path root;
    Folder() {
        char t[] = "/tmp/smbsrvXXXXXX";
        root = ::mkdtemp(t);
        fs::create_directory(root / "share");
    }
    ~Folder() { std::error_code e; fs::remove_all(root, e); }
    fs::path share() const { return root / "share"; }
    void put(const std::string& rel, const std::string& text) const { std::ofstream(share() / rel, std::ios::binary) << text; }
    std::string get(const std::string& rel) const {
        std::ifstream f(share() / rel, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }
};

struct Pair {
    Folder folder;
    int fds[2]{-1, -1};
    int dir = -1;
    std::thread server;
    int server_said = -1;
    Client* client = nullptr;

    explicit Pair(bool writable = true) {
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        dir = ::open(folder.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        server = std::thread([this, writable] {
            Server s(fds[1], {"Papers", dir, writable}, {{"anna", ntHash("right horse")}});
            server_said = s.run();
            ::shutdown(fds[1], SHUT_RDWR);
        });
        client = new Client(fds[0], 5000);
    }
    ~Pair() {
        delete client;
        ::shutdown(fds[0], SHUT_RDWR);
        server.join();
        ::close(fds[0]); ::close(fds[1]); ::close(dir);
    }
};

std::string readAll(Client& c, const std::string& path, int* e = nullptr) {
    std::string out;
    const int r = c.download(path, [&](const uint8_t* p, size_t n) { out.append(reinterpret_cast<const char*>(p), n); return true; });
    if (e) *e = r;
    return out;
}

int writeAll(Client& c, const std::string& path, const std::string& data) {
    size_t at = 0;
    return c.makeFile(path, [&](uint8_t* p, size_t n) { const size_t k = std::min(n, data.size() - at); std::memcpy(p, data.data() + at, k); at += k; return k; });
}

}  // namespace

TEST(SmbServer, SignsInAndListsShares) {
    Pair p;
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    std::vector<std::string> shares;
    ASSERT_EQ(p.client->shares(shares), 0);
    EXPECT_EQ(shares, std::vector<std::string>{"Papers"});
    EXPECT_EQ(p.client->share("papers"), 0);   // (any case, as Windows)
}

TEST(SmbServer, WrongPasswordOrPersonIsRefused) {
    {
        Pair p;
        EXPECT_NE(p.client->signIn("FREEBSDX", "anna", "wrong horse"), 0);
    }
    {
        Pair p;
        EXPECT_NE(p.client->signIn("FREEBSDX", "bob", "right horse"), 0);
    }
}

TEST(SmbServer, UnknownShareIsNotThere) {
    Pair p;
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    EXPECT_NE(p.client->share("Secret"), 0);
}

TEST(SmbServer, FilesInAndOut) {
    Pair p;
    p.folder.put("hello.txt", "hello there");
    fs::create_directory(p.folder.share() / "sub");
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);

    std::vector<Entry> list;
    ASSERT_EQ(p.client->list("", list), 0);
    std::vector<std::string> names;
    for (const auto& e : list) names.push_back(e.name + (e.info.folder() ? "/" : ""));
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"hello.txt", "sub/"}));

    EXPECT_EQ(readAll(*p.client, "hello.txt"), "hello there");
    Info info;
    ASSERT_EQ(p.client->stat("hello.txt", info), 0);
    EXPECT_EQ(info.size, 11u);
    EXPECT_FALSE(info.folder());

    ASSERT_EQ(writeAll(*p.client, "sub/new.txt", "made by the client"), 0);
    EXPECT_EQ(p.folder.get("sub/new.txt"), "made by the client");
    ASSERT_EQ(p.client->makeFolder("sub/deeper"), 0);
    EXPECT_TRUE(fs::is_directory(p.folder.share() / "sub/deeper"));
    ASSERT_EQ(p.client->rename("sub/new.txt", "sub/deeper/moved.txt", false), 0);
    EXPECT_EQ(p.folder.get("sub/deeper/moved.txt"), "made by the client");
    EXPECT_EQ(p.client->rename("hello.txt", "sub/deeper/moved.txt", false), EEXIST);
    ASSERT_EQ(p.client->remove("sub/deeper/moved.txt"), 0);
    EXPECT_FALSE(fs::exists(p.folder.share() / "sub/deeper/moved.txt"));
    ASSERT_EQ(p.client->remove("sub/deeper"), 0);
    EXPECT_NE(p.client->remove("sub/nothing"), 0);

    Room room;
    ASSERT_EQ(p.client->space("", room), 0);
    EXPECT_GT(room.total, 0u);
    EXPECT_LE(room.free, room.total);
}

// To Windows a name is the same whatever its capitals.
TEST(SmbServer, NamesWhateverTheCase) {
    Pair p;
    p.folder.put("Report.txt", "the one");
    fs::create_directories(p.folder.share() / "Łódź/Photos");
    p.folder.put("Łódź/Photos/One.txt", "1");
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);
    const auto names = [&p](const std::string& in) {
        std::string all;
        std::vector<std::string> v;
        for (const auto& e : fs::directory_iterator(p.folder.share() / in)) v.push_back(e.path().filename().string());
        std::sort(v.begin(), v.end());
        for (const auto& n : v) all += n + " ";
        return all;
    };
    EXPECT_EQ(readAll(*p.client, "REPORT.TXT"), "the one");
    EXPECT_EQ(readAll(*p.client, "łÓDŹ/photos/ONE.txt"), "1");
    // Something new goes into the folder that's there; what's there but for its case isn't made twice.
    ASSERT_EQ(writeAll(*p.client, "łódź/PHOTOS/Two.txt", "2"), 0);
    EXPECT_EQ(names("Łódź/Photos"), "One.txt Two.txt ");
    EXPECT_EQ(p.client->makeFolder("łódź"), EEXIST);
    EXPECT_EQ(names(""), "Report.txt Łódź ");
    // Its own name in other letters; never onto another one's.
    ASSERT_EQ(p.client->rename("report.txt", "REPORT.txt", false), 0);
    EXPECT_EQ(names(""), "REPORT.txt Łódź ");
    EXPECT_EQ(p.client->rename("Łódź/Photos/two.txt", "report.TXT", false), EEXIST);
    ASSERT_EQ(p.client->rename("Łódź/Photos/two.txt", "ŁÓDŹ/photos/TWO.txt", false), 0);
    EXPECT_EQ(names("Łódź/Photos"), "One.txt TWO.txt ");
    // Two that are two here: each is its own.
    p.folder.put("a.txt", "small");
    p.folder.put("A.txt", "large");
    EXPECT_EQ(readAll(*p.client, "a.txt"), "small");
    EXPECT_EQ(readAll(*p.client, "A.txt"), "large");
    ASSERT_EQ(p.client->remove("ŁÓDŹ/PHOTOS/one.TXT"), 0);
    EXPECT_EQ(names("Łódź/Photos"), "TWO.txt ");
    int e = 0;
    (void)readAll(*p.client, "łódź/nothing.txt", &e);
    EXPECT_NE(e, 0);
}

// "12:45.png" is a name here and none in Windows: it travels in other letters, both ways.
TEST(SmbServer, NamesWindowsDoesNotAllow) {
    const std::string all = "a\"*:<>?\\|b.";
    EXPECT_EQ(wireName(all), "a\xEF\x80\xA0\xEF\x80\xA1\xEF\x80\xA2\xEF\x80\xA3\xEF\x80\xA4\xEF\x80\xA5\xEF\x80\xA6\xEF\x80\xA7" "b\xEF\x80\xA9");
    for (const std::string& n : {all, std::string("사진 12:45 "), std::string(".a"), std::string(" a. b"), std::string("...")}) EXPECT_EQ(nameFromWire(wireName(n)), n);
    EXPECT_EQ(wireName(".."), "..");
    EXPECT_EQ(wirePath("a:b/c d/e."), "a\xEF\x80\xA2" "b/c d/e\xEF\x80\xA9");
    EXPECT_EQ(nameFromWire("\xEF\x80"), "\xEF\x80");

    Pair p;
    p.folder.put("Shot 12:45.png", "picture");
    p.folder.put("kept\xEF\x80\xA2raw.txt", "as a Mac left it");
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);
    std::vector<Entry> list;
    ASSERT_EQ(p.client->list("", list), 0);
    std::vector<std::string> names;
    for (const auto& e : list) names.push_back(e.name);
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"Shot 12:45.png", "kept:raw.txt"}));
    EXPECT_EQ(readAll(*p.client, "Shot 12:45.png"), "picture");
    EXPECT_EQ(readAll(*p.client, "shot 12:45.PNG"), "picture");
    EXPECT_EQ(readAll(*p.client, "kept:raw.txt"), "as a Mac left it");
    ASSERT_EQ(writeAll(*p.client, "why?.txt", "new"), 0);
    EXPECT_EQ(p.folder.get("why?.txt"), "new");
    ASSERT_EQ(p.client->rename("why?.txt", "what|then.", false), 0);
    EXPECT_EQ(p.folder.get("what|then."), "new");
    ASSERT_EQ(p.client->remove("what|then."), 0);
    // Never a way up.
    Info info;
    EXPECT_NE(p.client->stat("\xEF\x80\xA9", info), 0);
    EXPECT_NE(p.client->stat(".\xEF\x80\xA9/share/x", info), 0);
}

TEST(SmbServer, NamesAsAskedForWithStars) {
    EXPECT_TRUE(Server::matches("*.TXT", "one.txt"));
    EXPECT_TRUE(Server::matches("łódź*", "ŁÓDŹ 1.txt"));
    EXPECT_TRUE(Server::matches("??.txt", "사진.txt"));      // (two letters, six bytes)
    EXPECT_FALSE(Server::matches("?.txt", "사진.txt"));
    EXPECT_TRUE(Server::matches("*진.t?t", "사진.txt"));
    EXPECT_FALSE(Server::matches("??????.txt", "사진.txt"));
    EXPECT_FALSE(Server::matches("a?", "a"));
}

TEST(SmbServer, BigFileBothWays) {
    Pair p;
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);
    std::string big(3 * 1024 * 1024 + 5, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 + (i >> 9));
    ASSERT_EQ(writeAll(*p.client, "big.bin", big), 0);
    EXPECT_EQ(p.folder.get("big.bin"), big);
    EXPECT_EQ(readAll(*p.client, "big.bin"), big);
}

TEST(SmbServer, ReadOnlyShare) {
    Pair p(false);
    p.folder.put("keep.txt", "keep");
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);
    EXPECT_EQ(readAll(*p.client, "keep.txt"), "keep");
    EXPECT_EQ(writeAll(*p.client, "new.txt", "no"), EACCES);
    EXPECT_EQ(p.client->remove("keep.txt"), EACCES);
    EXPECT_EQ(p.client->makeFolder("dir"), EACCES);
    EXPECT_NE(p.client->rename("keep.txt", "other.txt", false), 0);
    EXPECT_TRUE(fs::exists(p.folder.share() / "keep.txt"));
    EXPECT_FALSE(fs::exists(p.folder.share() / "new.txt"));
}

TEST(SmbServer, NothingOutsideTheFolder) {
    Pair p;
    std::ofstream(p.folder.root / "outside.txt") << "private";
    fs::create_symlink(p.folder.root / "outside.txt", p.folder.share() / "link-out");
    fs::create_symlink(p.folder.root, p.folder.share() / "dir-out");
    p.folder.put("inside.txt", "fine");
    fs::create_symlink("inside.txt", p.folder.share() / "link-in");
    ASSERT_EQ(p.client->signIn("FREEBSDX", "anna", "right horse"), 0);
    ASSERT_EQ(p.client->share("Papers"), 0);
    int e = 0;
    EXPECT_EQ(readAll(*p.client, "../outside.txt", &e), ""); EXPECT_NE(e, 0);
    EXPECT_EQ(readAll(*p.client, "link-out", &e), ""); EXPECT_NE(e, 0);
    EXPECT_EQ(readAll(*p.client, "dir-out/outside.txt", &e), ""); EXPECT_NE(e, 0);
    EXPECT_NE(writeAll(*p.client, "dir-out/planted.txt", "x"), 0);
    EXPECT_FALSE(fs::exists(p.folder.root / "planted.txt"));
    EXPECT_EQ(readAll(*p.client, "link-in"), "fine");   // (a link that stays inside is followed)
    std::vector<Entry> list;
    ASSERT_EQ(p.client->list("", list), 0);
    for (const auto& x : list) { EXPECT_NE(x.name, "link-out"); EXPECT_NE(x.name, "dir-out"); }
    EXPECT_NE(p.client->rename("inside.txt", "../escaped.txt", false), 0);
    EXPECT_FALSE(fs::exists(p.folder.root / "escaped.txt"));
    EXPECT_NE(p.client->remove(""), 0);   // (never the share itself)
}

TEST(SmbServer, AFolderForSomePeopleOnly) {
    // Two people who may sign in; one folder for everyone, one for anna alone.
    Folder all, hers;
    hers.put("diary.txt", "dear diary");
    const auto as = [&](const std::string& who, const std::string& password, std::vector<std::string>& listed, int& opened_hers, int& opened_all) {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        const int d1 = ::open(all.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const int d2 = ::open(hers.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        std::thread server([&] {
            Server s(fds[1], std::vector<ShareSpec>{{"All", d1, false, {}}, {"Annas", d2, true, {"anna"}}},
                     {{"anna", ntHash("right horse")}, {"bob", ntHash("bob's horse")}});
            (void)s.run();
            ::shutdown(fds[1], SHUT_RDWR);
        });
        {
            Client c(fds[0], 5000);
            ASSERT_EQ(c.signIn("FREEBSDX", who, password), 0);
            ASSERT_EQ(c.shares(listed), 0);
            opened_hers = c.share("annas");          // (any case: still hers)
            opened_all = c.share("All");
        }
        ::shutdown(fds[0], SHUT_RDWR);
        server.join();
        ::close(fds[0]); ::close(fds[1]); ::close(d1); ::close(d2);
    };
    std::vector<std::string> listed;
    int hers_opened = -1, all_opened = -1;
    as("bob", "bob's horse", listed, hers_opened, all_opened);
    EXPECT_EQ(listed, std::vector<std::string>{"All"});   // (hers isn't even listed for him)
    EXPECT_NE(hers_opened, 0);
    EXPECT_EQ(all_opened, 0);
    listed.clear();
    as("ANNA", "right horse", listed, hers_opened, all_opened);   // (her name in any case)
    EXPECT_EQ(listed, (std::vector<std::string>{"All", "Annas"}));
    EXPECT_EQ(hers_opened, 0);
    EXPECT_EQ(all_opened, 0);
}

TEST(SmbServer, ThreeWrongPasswordsEndTheConnection) {
    // Each wrong one waits longer (1 s, 2 s, 4 s); the third ends it, so the listener can count.
    Folder f;
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    const int dir = ::open(f.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int said = -1;
    std::thread server([&] {
        Server s(fds[1], {"Papers", dir, false}, {{"anna", ntHash("right horse")}});
        said = s.run();
        ::shutdown(fds[1], SHUT_RDWR);
    });
    const auto began = std::chrono::steady_clock::now();
    for (int i = 0; i < 4; ++i) {                                // (the fourth finds it ended)
        Client c(fds[0], 10000);
        EXPECT_NE(c.signIn("FREEBSDX", "anna", "wrong horse"), 0);
    }
    const auto took = std::chrono::steady_clock::now() - began;
    ::shutdown(fds[0], SHUT_RDWR);
    server.join();
    ::close(fds[0]); ::close(fds[1]); ::close(dir);
    EXPECT_EQ(said, EAUTH);
    EXPECT_GE(took, std::chrono::milliseconds(6900));             // (1 + 2 + 4 s)
    EXPECT_LT(took, std::chrono::seconds(9));                      // (and no more: ended at the third)
}

TEST(SmbServer, ItWaitsOnlySoLong) {
    // Nothing said after connecting: ended once the time to sign in is up. Signed in, then quiet:
    // ended once the idle time is up.
    Folder f;
    const int dir = ::open(f.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    for (const bool sign_in : {false, true}) {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        int said = -1;
        std::thread server([&] {
            Server s(fds[1], {"Papers", dir, false}, {{"anna", ntHash("right horse")}});
            s.limits(std::chrono::seconds(1), std::chrono::seconds(2), std::chrono::seconds(1));
            said = s.run();
            ::shutdown(fds[1], SHUT_RDWR);
        });
        const auto began = std::chrono::steady_clock::now();
        {
            Client c(fds[0], 5000);
            if (sign_in) ASSERT_EQ(c.signIn("FREEBSDX", "anna", "right horse"), 0);
            pollfd p{fds[0], POLLIN, 0};
            ASSERT_EQ(::poll(&p, 1, 6000), 1) << sign_in;               // (the server's end, not ours)
            const auto took = std::chrono::steady_clock::now() - began;
            EXPECT_GE(took, std::chrono::milliseconds(sign_in ? 1900 : 900)) << sign_in;
            EXPECT_LT(took, std::chrono::seconds(5)) << sign_in;
        }
        server.join();
        ::close(fds[0]); ::close(fds[1]);
        EXPECT_EQ(said, 0) << sign_in;
    }
    ::close(dir);
}

TEST(SmbServer, AGuestOnlyWhereLetIn) {
    // Three folders: for guests (read-only), read-only but not for guests, and one marked for
    // guests that's writable (so not theirs after all).
    Folder open, closed, wide;
    open.put("menu.txt", "soup");
    closed.put("diary.txt", "dear diary");
    struct Got { int signed_in = -1, opened = -1, closed = -1, wide = -1; bool guest = false; std::string read; std::vector<std::string> listed; };
    const auto as = [&](bool let_in, const std::string& who, const std::string& password) {
        Got g;
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        const int d1 = ::open(open.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const int d2 = ::open(closed.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const int d3 = ::open(wide.share().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        std::thread server([&] {
            ShareSpec a{"Menu", d1, false, {}}, b{"Diary", d2, false, {}}, c{"Wide", d3, true, {}};
            a.guest = true;
            c.guest = true;
            Server s(fds[1], std::vector<ShareSpec>{a, b, c}, {{"anna", ntHash("right horse")}});
            s.allowGuest(let_in);
            (void)s.run();
            ::shutdown(fds[1], SHUT_RDWR);
        });
        {
            Client cl(fds[0], 5000);
            g.signed_in = cl.signIn("FREEBSDX", who, password);
            if (g.signed_in == 0) {
                g.guest = cl.guest();
                (void)cl.shares(g.listed);
                g.closed = cl.share("Diary");
                g.wide = cl.share("Wide");
                g.opened = cl.share("Menu");
                if (g.opened == 0) g.read = readAll(cl, "menu.txt");
            }
        }
        ::shutdown(fds[0], SHUT_RDWR);
        server.join();
        ::close(fds[0]); ::close(fds[1]); ::close(d1); ::close(d2); ::close(d3);
        return g;
    };

    EXPECT_NE(as(false, "", "").signed_in, 0);                 // (no guests unless let in)

    const Got guest = as(true, "", "");
    ASSERT_EQ(guest.signed_in, 0);
    EXPECT_TRUE(guest.guest);
    EXPECT_EQ(guest.listed, std::vector<std::string>{"Menu"});
    EXPECT_EQ(guest.opened, 0);
    EXPECT_EQ(guest.read, "soup");
    EXPECT_NE(guest.closed, 0);
    EXPECT_NE(guest.wide, 0);                                    // (writable: never a guest's)

    EXPECT_NE(as(true, "anna", "wrong horse").signed_in, 0);   // (hers, wrong: not a guest)
    EXPECT_NE(as(true, "ANNA", "wrong horse").signed_in, 0);

    const Got anna = as(true, "anna", "right horse");          // (still herself, signed)
    ASSERT_EQ(anna.signed_in, 0);
    EXPECT_FALSE(anna.guest);
    EXPECT_EQ(anna.listed, (std::vector<std::string>{"Menu", "Diary", "Wide"}));
    EXPECT_EQ(anna.closed, 0);
    EXPECT_EQ(anna.read, "soup");
}
