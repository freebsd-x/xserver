// Another computer's shared folder in Files (media_ops.h's openShare). XSMB says where the
// helper is: the made-up one (xsmb_fake.cc), or the real one with a Samba server of the test's
// own (tests/smb/real_share.py, which says so with SHARE_PORT).
#include "xserver/media_ops.h"
#include "xserver/keychain_store.h"
#include "xserver/net_shares.h"
#include "shared/protocol.h"
#include "xserver/share_names.h"

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <sstream>

using namespace fbx::xserver;
namespace fs = std::filesystem;
using fileops::Choice;

namespace {

void write(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
std::string read(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
std::string said(const char* name) { const char* v = std::getenv(name); return v ? v : ""; }
size_t in(const std::string& folder) { return static_cast<size_t>(std::distance(fs::directory_iterator(folder), fs::directory_iterator{})); }

struct Shares : ::testing::Test {
    const bool real = !said("SHARE_PORT").empty();
    std::string top, home, there, root;          // `there`: the shared folder, as its own computer has it
    mediaops::Share share{"nas.local", "Papers", "sam", "made-up-52!", 445};
    std::unique_ptr<fileops::Areas> areas;
    fileops::Hooks replace;

    void SetUp() override {
        char t[] = "/tmp/fbx-shares-XXXXXX";
        top = fs::canonical(::mkdtemp(t)).string();
        home = top + "/home";
        root = top + "/net/Papers on nas.local";
        fs::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        ::setenv("FBX_NEARBY", "none", 1);                       // (nothing's looked for on the real network)
        if (real) {
            there = said("SHARE_DISK");
            share = {"127.0.0.1", "Papers", said("SHARE_USER"), said("SHARE_PASSWORD"), static_cast<uint16_t>(std::atoi(said("SHARE_PORT").c_str()))};
            for (const auto& x : fs::directory_iterator(there)) fs::remove_all(x.path());
        } else {
            there = top + "/shares/Papers";
            fs::create_directories(there);
            write(there + ".password", share.password);
            ::setenv("FBX_FAKE_SHARES", (top + "/shares").c_str(), 1);
        }
        areas = std::make_unique<fileops::Areas>(home, std::vector<fileops::Area>{});
        replace.ask = [](const std::string&, bool) { return Choice::Replace; };
    }
    void TearDown() override {
        mediaops::closeAll();
        std::error_code e;
        fs::remove_all(top, e);
    }
    void open() { ASSERT_EQ(0, mediaops::openShare(root, share)); }
    std::vector<std::string> names(const std::string& path, bool hidden = true) {
        std::vector<fileops::Entry> got;
        EXPECT_EQ(0, mediaops::list(path, got, hidden));
        std::vector<std::string> out;
        for (const auto& x : got) out.push_back(x.name);
        std::sort(out.begin(), out.end());
        return out;
    }
};
using Names = std::vector<std::string>;

TEST(ShareNames, WhatCantBeOneIsRefused) {
    for (const char* good : {"nas.local", "192.168.0.7", "NAS", "my-nas_2"}) EXPECT_TRUE(shares::goodComputer(good)) << good;
    for (const char* bad : {"", "-N", ".", "a..b", "a/b", "a b", "user@nas", "nas:445", "a%2f", "[::1]"}) EXPECT_FALSE(shares::goodComputer(bad)) << bad;
    for (const char* good : {"Papers", "한글 폴더", "C$", "a%b", "it's"}) EXPECT_TRUE(shares::goodFolder(good)) << good;
    for (const char* bad : {"", ".", "..", "a/b", "a\\b", "a:b", "a?b", "a\nb"}) EXPECT_FALSE(shares::goodFolder(bad)) << bad;
    for (const char* good : {"a.txt", "한글.txt", "50% & more; it's #1", ".hidden", "a..b", " x"}) EXPECT_TRUE(shares::goodNewName(good)) << good;
    for (const char* bad : {"", ".", "..", "a/b", "a\\b", "..\\up", "a:b", "10:30.png", "what?", "a*", "\"a\"", "<a>", "a|b", "a\nb"}) EXPECT_FALSE(shares::goodNewName(bad)) << bad;
    for (const char* good : {"", "sam", "WORK\\sam", "sam@work.example"}) EXPECT_TRUE(shares::goodUser(good)) << good;
    for (const char* bad : {"\\sam", "WORK\\", "a\\b\\c", "a/b", "a\tb"}) EXPECT_FALSE(shares::goodUser(bad)) << bad;
}

TEST(ShareNames, NothingInANameMeansAnythingInItsAddress) {
    EXPECT_EQ("smb://nas/Papers", shares::address("nas", "Papers", ""));
    EXPECT_EQ("smb://nas/a%20b/50%25/x%3Fy%23z", shares::address("nas", "a b", "50%/x?y#z"));
    EXPECT_EQ("smb://nas/P/%ED%95%9C", shares::address("nas", "P", "한"));
}

TEST_F(Shares, WhyItDoesntOpen) {
    auto s = share;
    s.password = "wrong";
    EXPECT_EQ(EACCES, mediaops::openShare(root, s));
    s = share;
    s.folder = "Nothing";
    EXPECT_EQ(ENOENT, mediaops::openShare(root, s));
    s = share;
    s.computer = "-N";
    EXPECT_EQ(EINVAL, mediaops::openShare(root, s));
    s = share;
    s.password = std::string(1001, 'x');
    EXPECT_EQ(EINVAL, mediaops::openShare(root, s));
    EXPECT_FALSE(mediaops::owns(root));
}

TEST_F(Shares, WithNoHelperItSaysSo) {
    mediaops::setShareProgram("/nonexistent/xsmb");
    EXPECT_NE(0, mediaops::openShare(root, share));
    mediaops::setShareProgram("");
    open();
}

TEST_F(Shares, AHelperOfAnotherDayIsRefused) {
    if (real) GTEST_SKIP() << "the made-up one's";
    for (const char* wire : {"0", "1", "3"}) {
        ::setenv("FBX_FAKE_SHARES_WIRE", wire, 1);
        EXPECT_EQ(EPROTONOSUPPORT, mediaops::openShare(root, share)) << wire;
        auto s = share;
        s.password = "wrong";
        EXPECT_EQ(EPROTONOSUPPORT, mediaops::openShare(root, s)) << "its other answers aren't gone by";
        EXPECT_FALSE(mediaops::owns(root));
    }
    ::unsetenv("FBX_FAKE_SHARES_WIRE");
    EXPECT_NE(netshares::openText(ENOTSUP), netshares::openText(EPROTONOSUPPORT));
    open();
}

TEST_F(Shares, ItsFoldersAreListed) {
    Names got;
    // (A Samba just started starts what lists its folders when it's first asked, and gives that ten
    // seconds: on a busy disk that isn't enough, and it's there for the next one who asks.)
    int listed = mediaops::shareFolders(share, got);
    for (int i = 0; real && listed == ENOTCONN && i < 2; ++i) listed = mediaops::shareFolders(share, got);
    ASSERT_EQ(0, listed);
    if (real) EXPECT_EQ((Names{"Papers"}), got);
    else {
        for (const char* name : {"music", "secret$", "한글 폴더"}) fs::create_directories(top + "/shares/" + name);
        write(top + "/shares/.password", share.password);
        ASSERT_EQ(0, mediaops::shareFolders(share, got));
        EXPECT_EQ((Names{"music", "Papers", "한글 폴더"}), got) << "hidden ones, or what can't be a name";
    }
    const std::string right = share.password;
    share.password = "wrong";
    EXPECT_EQ(EACCES, mediaops::shareFolders(share, got));
    EXPECT_TRUE(got.empty());
    share.password = right;
    share.computer = "-x";
    EXPECT_EQ(EINVAL, mediaops::shareFolders(share, got));
}

TEST_F(Shares, ItsFilesAreListed) {
    write(there + "/hello.txt", "hello");
    write(there + "/.hidden", "h");
    write(there + "/한글 폴더/50% #1?.txt", "odd");
    open();
    EXPECT_TRUE(mediaops::owns(root + "/hello.txt"));
    EXPECT_EQ((Names{".hidden", "hello.txt", "한글 폴더"}), names(root));
    EXPECT_EQ((Names{"hello.txt", "한글 폴더"}), names(root, false));
    std::vector<fileops::Entry> got;
    ASSERT_EQ(0, mediaops::list(root, got, false));
    for (const auto& x : got) {
        if (x.name == "hello.txt") { EXPECT_EQ(5, x.size); EXPECT_EQ(fileops::Kind::File, x.kind); EXPECT_NEAR(static_cast<double>(::time(nullptr)), static_cast<double>(x.mtime), 30); }
        else EXPECT_EQ(fileops::Kind::Folder, x.kind);
    }
    if (!real) EXPECT_EQ((Names{"50% #1?.txt"}), names(root + "/한글 폴더"));   // (Windows allows no "?": Samba gives such a name another)
    EXPECT_GT(mediaops::space(root), 1u << 20);
    EXPECT_EQ(ENOENT, mediaops::list(root + "/not there", got, false));
}

// What's added, changed or removed on the other computer while it's open here is seen when it's listed again.
TEST_F(Shares, WhatComesLaterThereIsSeen) {
    open();
    EXPECT_EQ(Names{}, names(root));
    write(there + "/사진.jfif", std::string(3941170, 'j'));
    EXPECT_EQ(Names{"사진.jfif"}, names(root));
    write(there + "/b.txt", "b");
    EXPECT_EQ((Names{"b.txt", "사진.jfif"}), names(root));
    fs::remove(there + "/b.txt");
    EXPECT_EQ(Names{"사진.jfif"}, names(root));
}

TEST_F(Shares, CopiedBothWaysTheyreTheSame) {
    std::string big(5 << 20, '\0');
    uint32_t x = 2463534242u;
    for (auto& c : big) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; c = static_cast<char>(x); }
    write(home + "/album/big", big);
    write(home + "/album/inner/empty", "");
    open();
    auto o = mediaops::copy(*areas, {home + "/album"}, root, replace, false);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ(big, read(there + "/album/big"));
    EXPECT_TRUE(fs::exists(there + "/album/inner/empty"));
    EXPECT_EQ(2u, in(there + "/album")) << "something hidden was left";
    fs::create_directories(home + "/back");
    o = mediaops::copy(*areas, {root + "/album"}, home + "/back", replace, false);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ(big, read(home + "/back/album/big"));
}

TEST_F(Shares, WhatsReplacedThereIsInTheTrashHere) {
    write(there + "/memo.txt", "the old one");
    write(home + "/memo.txt", "new");
    open();
    const auto o = mediaops::copy(*areas, {home + "/memo.txt"}, root, replace, false);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ("new", read(there + "/memo.txt"));
    EXPECT_EQ(1u, in(there));
    std::vector<fileops::Entry> trash;
    ASSERT_EQ(0, fileops::listTrash(*areas, trash));
    ASSERT_EQ(1u, trash.size());
    EXPECT_EQ("the old one", read(trash[0].path));
}

TEST_F(Shares, NothingsReplacedUnasked) {
    write(there + "/memo.txt", "the old one");
    write(home + "/memo.txt", "new");
    open();
    fileops::Hooks keep;
    keep.ask = [](const std::string&, bool) { return Choice::Skip; };
    (void)mediaops::copy(*areas, {home + "/memo.txt"}, root, keep, false);
    EXPECT_EQ("the old one", read(there + "/memo.txt"));
}

TEST_F(Shares, StoppedNothingsLeftThere) {
    write(home + "/big", std::string(8 << 20, 'x'));
    open();
    std::atomic<bool> stop{false};
    fileops::Hooks h;
    h.stop = &stop;
    h.progress = [&](const fileops::Progress& p) { if (p.bytes > (2u << 20)) stop = true; };
    const auto o = mediaops::copy(*areas, {home + "/big"}, root, h, false);
    EXPECT_TRUE(o.stopped);
    EXPECT_EQ(0u, in(there));
    stop = false;
    EXPECT_TRUE(names(root).empty()) << "it doesn't answer any more";
}

TEST_F(Shares, MovedFromThereItsGoneThere) {
    write(there + "/letters/a", "a");
    open();
    const auto o = mediaops::copy(*areas, {root + "/letters"}, home, replace, true);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ("a", read(home + "/letters/a"));
    EXPECT_FALSE(fs::exists(there + "/letters"));
}

TEST_F(Shares, FoldersMadeAndDeleted) {
    write(there + "/old/in/a", "a");
    open();
    std::string name = "New";
    EXPECT_EQ(0, mediaops::makeFolder(root, name));
    EXPECT_TRUE(fs::is_directory(there + "/New"));
    name = "New";
    EXPECT_EQ(0, mediaops::makeFolder(root, name));
    EXPECT_NE("New", name);
    const auto o = mediaops::remove({root + "/old"}, fileops::Hooks{});
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_FALSE(fs::exists(there + "/old"));
}

// The real server gone in the middle (real_share.py runs this one last, by itself).
TEST_F(Shares, ARealOneGoneIsSaid) {
    const int server = std::atoi(said("SHARE_SERVER").c_str());
    if (server <= 1) GTEST_SKIP();
    write(there + "/a.txt", "a");
    open();
    EXPECT_EQ(Names{"a.txt"}, names(root));
    ASSERT_EQ(0, ::killpg(server, SIGKILL));
    std::vector<fileops::Entry> got;
    EXPECT_EQ(ENOTCONN, mediaops::list(root, got, true));
    EXPECT_EQ(ENOTCONN, mediaops::list(root, got, true));       // (and not that it isn't allowed)
}

TEST_F(Shares, ALostConnectionIsSaid) {
    if (real) GTEST_SKIP() << "the made-up one's";
    write(there + "/a", "a");
    open();
    write(there + ".lost", "");
    std::vector<fileops::Entry> got;
    EXPECT_FALSE(mediaops::lost(root));
    EXPECT_EQ(ENOTCONN, mediaops::list(root, got, false));
    EXPECT_TRUE(mediaops::lost(root));
    write(home + "/b", "b");
    const auto o = mediaops::copy(*areas, {home + "/b"}, root, replace, false);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ("b", read(home + "/b"));
}

// The list of them (net_shares.h).
struct Listed : Shares {
    void SetUp() override { Shares::SetUp(); netshares::setFile(top + "/list"); keychain::setFile(top + "/keychain"); }
    void TearDown() override { netshares::setFile(""); keychain::setFile(""); Shares::TearDown(); }
};

TEST_F(Listed, OnceOpenedItsKeptButNotItsPassword) {
    std::string path;
    ASSERT_EQ(0, netshares::open(share, path));
    EXPECT_EQ("/network/Papers (" + share.computer + ")", path);
    auto all = netshares::list();
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ(path, all[0].path);
    EXPECT_EQ(share.user, all[0].user);
    EXPECT_EQ(std::string::npos, read(top + "/list").find(share.password));
    EXPECT_EQ(fs::perms::none, fs::status(top + "/list").permissions() & fs::perms(077)) << "others can read it";
    EXPECT_TRUE(netshares::owns(path + "/a"));
    EXPECT_EQ(0, netshares::close(path));
    EXPECT_EQ(ENOENT, netshares::close(path));
    all = netshares::list();
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("", all[0].path);
    EXPECT_EQ(0, netshares::forget(share.computer, "PAPERS"));
    EXPECT_TRUE(netshares::list().empty());
    EXPECT_EQ(ENOENT, netshares::forget(share.computer, share.folder));
}

TEST_F(Listed, OneThatDidntOpenIsntKept) {
    std::string path;
    share.password = "wrong";
    EXPECT_EQ(EACCES, netshares::open(share, path));
    EXPECT_TRUE(netshares::list().empty());
}

TEST_F(Listed, WhatIsntAShareInTheFileIsLeftOut) {
    write(top + "/list", "+\ncomputer=nas.local\nfolder=Papers\nuser=sam\n+\ncomputer=-N\nfolder=x\n+\ncomputer=nas.local\nfolder=../etc\n+\ncomputer=NAS.local\nfolder=papers\n+\nfolder=y\nrubbish\n");
    const auto all = netshares::list();
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("Papers", all[0].folder);
}

TEST_F(Listed, ALostOneIsClosedAndCanBeOpenedAgain) {
    if (real) GTEST_SKIP() << "the made-up one's";
    std::string path;
    ASSERT_EQ(0, netshares::open(share, path));
    write(there + ".lost", "");
    std::vector<fileops::Entry> got;
    EXPECT_EQ(ENOTCONN, mediaops::list(path, got, false));
    ASSERT_EQ(1u, netshares::list().size());
    EXPECT_EQ("", netshares::list()[0].path);
    fs::remove(there + ".lost");
    EXPECT_EQ(0, netshares::open(share, path));
    EXPECT_EQ(path, netshares::list()[0].path);
}

TEST_F(Listed, FoundNearbyItsAddressIsKept) {
    if (real) GTEST_SKIP() << "the made-up one's";
    write(top + "/shares/.at", "192.0.2.7\n");                     // (its name can't be looked up)
    std::string path;
    EXPECT_EQ(EHOSTUNREACH, netshares::open(share, path));
    share.address = "192.0.2.7";
    ASSERT_EQ(0, netshares::open(share, path));
    netshares::close(path);
    share.address = "";
    path.clear();
    EXPECT_EQ(fbx::shared::kShareMoved, netshares::open(share, path)) << "a password went where nobody said they're it";
    EXPECT_EQ("192.0.2.7", path);
    share.address = path;                                        // (a yes to that)
    EXPECT_EQ(0, netshares::open(share, path));
    ASSERT_EQ(1u, netshares::list().size());
    EXPECT_EQ("192.0.2.7", netshares::list()[0].address);
    EXPECT_EQ("Papers (nas.local)", netshares::list()[0].name());
    netshares::close(path);
    share.address = "nas/x";
    EXPECT_EQ(EINVAL, netshares::open(share, path));
}

TEST_F(Listed, ItsPasswordIsKeptIfAskedFor) {
    std::string path;
    EXPECT_EQ(fbx::shared::kShareKeychainNew, netshares::open(share, path, {false, true, ""}));
    EXPECT_TRUE(netshares::list().empty()) << "opened without what was asked for";
    ASSERT_EQ(0, netshares::open(share, path, {false, true, "of-the-keychain"}));
    ASSERT_TRUE(netshares::list().at(0).kept);
    for (const char* f : {"/list", "/keychain"}) EXPECT_EQ(std::string::npos, read(top + f).find(share.password)) << f;

    // Opened again without it, the keychain unlocked; locked, by the keychain's password only.
    auto without = share;
    without.password.clear();
    ASSERT_EQ(0, netshares::close(path));
    EXPECT_EQ(0, netshares::open(without, path, {true, false, ""}));
    ASSERT_EQ(0, netshares::close(path));
    keychain::lock();
    EXPECT_EQ(fbx::shared::kShareKeychainLocked, netshares::open(without, path, {true, false, ""}));
    EXPECT_EQ(fbx::shared::kShareKeychainWrong, netshares::open(without, path, {true, false, "mistyped"}));
    EXPECT_EQ(0, netshares::open(without, path, {true, false, "of-the-keychain"}));
    EXPECT_TRUE(netshares::list().at(0).kept);

    // Forgotten: the share stays, and asks.
    EXPECT_EQ(0, netshares::forgetPassword(share.computer, share.folder));
    EXPECT_FALSE(netshares::list().at(0).kept);
    EXPECT_TRUE(keychain::names().empty());
    ASSERT_EQ(0, netshares::close(path));
    EXPECT_EQ(fbx::shared::kShareNotKept, netshares::open(without, path, {true, false, ""}));
}

TEST_F(Listed, AWrongPasswordIsntKept_AndOneNotWantedAnyMoreGoes) {
    std::string path;
    auto wrong = share;
    wrong.password = "wrong";
    EXPECT_EQ(EACCES, netshares::open(wrong, path, {false, true, "of-the-keychain"}));
    EXPECT_TRUE(keychain::names().empty());
    ASSERT_EQ(0, netshares::open(share, path, {false, true, ""}));
    EXPECT_EQ(1u, keychain::names().size());
    ASSERT_EQ(0, netshares::close(path));
    ASSERT_EQ(0, netshares::open(share, path));              // typed, and not to be kept
    EXPECT_TRUE(keychain::names().empty());
    EXPECT_FALSE(netshares::list().at(0).kept);
    ASSERT_EQ(0, netshares::close(path));
    ASSERT_EQ(0, netshares::open(share, path, {false, true, ""}));
    keychain::lock();
    EXPECT_EQ(0, netshares::forget(share.computer, share.folder));
    EXPECT_TRUE(keychain::names().empty()) << "left behind by the share";
}

}  // namespace
