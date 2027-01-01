// What Files does to files (file_ops.h), on folders made for it: a home in /tmp, and
// another place beside the test, on another file system where there is one.
#include "xserver/file_ops.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace fbx::xserver;
using namespace fbx::xserver::fileops;
namespace fs = std::filesystem;

namespace {

class FileOps : public ::testing::Test {
protected:
    std::string home, other, outside;
    std::optional<Areas> areas;
    Hooks quiet;

    static std::string made(std::string pattern) {
        EXPECT_TRUE(::mkdtemp(pattern.data())) << pattern;
        return fs::canonical(pattern).string();
    }
    void SetUp() override {
        home = made("/tmp/fbx-fileops-home-XXXXXX");
        outside = made("/tmp/fbx-fileops-outside-XXXXXX");
        other = made("./fbx-fileops-other-XXXXXX");
        areas.emplace(home, std::vector<Area>{{other, true, {}}});
        write(outside + "/secret", "secret");
    }
    void TearDown() override {
        EXPECT_EQ("secret", read(outside + "/secret")) << "something reached outside";
        EXPECT_EQ(1, count(outside));
        for (const auto& d : {home, other, outside}) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec))
                if (it->is_directory(ec) && !it->is_symlink(ec)) fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
            fs::remove_all(d, ec);
        }
    }
    static void write(const std::string& p, const std::string& text) {
        fs::create_directories(fs::path(p).parent_path());
        std::ofstream(p) << text;
    }
    static std::string read(const std::string& p) {
        std::ifstream in(p);
        std::stringstream s;
        s << in.rdbuf();
        return s.str();
    }
    static long count(const std::string& d) { return std::distance(fs::directory_iterator(d), fs::directory_iterator{}); }
    static bool nothingHalfDone(const std::string& d) {
        for (const auto& e : fs::recursive_directory_iterator(d))
            if (e.path().filename().string().starts_with(".fbx-part")) return false;
        return true;
    }
    [[nodiscard]] bool twoDrives() const {
        struct stat a{}, b{};
        return ::stat(home.c_str(), &a) == 0 && ::stat(other.c_str(), &b) == 0 && a.st_dev != b.st_dev;
    }
    Hooks answering(Choice c, int* asked = nullptr) {
        Hooks h;
        h.ask = [c, asked](const std::string&, bool) { if (asked) ++*asked; return c; };
        return h;
    }
    std::vector<Entry> inTrash() {
        std::vector<Entry> t;
        EXPECT_EQ(0, listTrash(*areas, t));
        return t;
    }
};

}  // namespace

TEST_F(FileOps, ListsWhatsThere) {
    const std::string lang = "아주 긴 이름의 파일입니다 이것은 마흔세 바이트를 훌쩍 넘는 이름이에요.txt";
    write(home + "/" + lang, "12345");
    write(home + "/b/in", "");
    write(home + "/.hidden", "");
    fs::create_symlink(home + "/b", home + "/zlink");
    fs::create_symlink("/nowhere/at/all", home + "/dead");
    std::vector<Entry> e;
    ASSERT_EQ(0, list(*areas, home, e));
    ASSERT_EQ(4u, e.size());
    EXPECT_EQ("b", e[0].name);
    EXPECT_EQ("zlink", e[1].name);
    EXPECT_EQ(Kind::Folder, e[1].kind);
    EXPECT_TRUE(e[1].link);
    EXPECT_EQ("dead", e[2].name);
    EXPECT_EQ(Kind::Other, e[2].kind);
    EXPECT_EQ(lang, e[3].name);
    EXPECT_EQ(5, e[3].size);
}

TEST_F(FileOps, StaysInItsAreas) {
    write(home + "/a", "a");
    fs::create_symlink(outside, home + "/out");
    std::vector<Entry> e;
    for (const std::string& p : {outside, home + "/out", home + "/../" + fs::path(outside).filename().string(), std::string("/"), std::string("/etc"),
                                 std::string(""), std::string("a"), home + "x", std::string(5000, '/')})
        EXPECT_NE(0, list(*areas, p, e)) << p;
    EXPECT_TRUE(e.empty());
    for (const std::string& dest : {outside, home + "/out"}) {
        EXPECT_EQ(1u, copy(*areas, {home + "/a"}, dest, quiet).failed);
        EXPECT_EQ(1u, move(*areas, {home + "/a"}, dest, quiet).failed);
        std::string n = "new";
        EXPECT_NE(0, makeFolder(*areas, dest, n));
    }
    EXPECT_EQ(1u, copy(*areas, {outside + "/secret"}, home, quiet).failed);
    EXPECT_EQ(1u, copy(*areas, {home + "/out/secret"}, home, quiet).failed);
    EXPECT_EQ(1u, trash(*areas, {outside + "/secret"}, quiet).failed);
    EXPECT_EQ(1u, trash(*areas, {home + "/out/secret"}, quiet).failed);
    EXPECT_NE(0, rename(*areas, home + "/out/secret", "x"));
    for (const char* n : {"", ".", "..", "../x", "a/b"}) EXPECT_NE(0, rename(*areas, home + "/a", n)) << n;
    EXPECT_EQ(1u, trash(*areas, {home}, quiet).failed);             // the home folder itself
    EXPECT_EQ(1u, trash(*areas, {home + "/."}, quiet).failed);
    EXPECT_EQ("a", read(home + "/a"));
    // The link itself goes, not what it's to.
    EXPECT_EQ(1u, trash(*areas, {home + "/out"}, quiet).done);
    EXPECT_EQ(1u, emptyTrash(*areas, quiet).done);
}

TEST_F(FileOps, CopiesAWholeFolder) {
    write(home + "/src/deep/er/file", std::string(3'000'000, 'x') + "end");
    write(home + "/src/.hidden", "h");
    ::chmod((home + "/src/.hidden").c_str(), 04755);
    fs::create_symlink("deep", home + "/src/link");
    fs::create_symlink(outside, home + "/src/out");
    fs::last_write_time(home + "/src/.hidden", fs::file_time_type(std::chrono::seconds(1'000'000'000)));
    fs::create_directories(home + "/to");
    Progress last;
    Hooks h;
    h.progress = [&](const Progress& p) { last = p; };
    for (const auto& dest : {home + "/to", other}) {
        const Outcome o = copy(*areas, {home + "/src"}, dest, h);
        EXPECT_EQ(1u, o.done) << errorText(o.error);
        EXPECT_EQ(3'000'003u, read(dest + "/src/deep/er/file").size());
        EXPECT_EQ("h", read(dest + "/src/.hidden"));
        struct stat st{};
        ASSERT_EQ(0, ::stat((dest + "/src/.hidden").c_str(), &st));
        EXPECT_EQ(0755u, st.st_mode & 07777u);                      // not set-user-ID
        EXPECT_EQ(1'000'000'000, st.st_mtim.tv_sec);
        EXPECT_EQ("deep", fs::read_symlink(dest + "/src/link"));
        EXPECT_TRUE(fs::is_symlink(dest + "/src/out"));             // the link, not a copy of outside
        EXPECT_EQ(3'000'004u, last.total);
        EXPECT_EQ(last.total, last.bytes);
        EXPECT_TRUE(nothingHalfDone(dest));
    }
    EXPECT_EQ(3'000'003u, read(home + "/src/deep/er/file").size());
}

TEST_F(FileOps, NotIntoItself) {
    write(home + "/a/b/c", "c");
    EXPECT_EQ(EINVAL, copy(*areas, {home + "/a"}, home + "/a", quiet).error);
    EXPECT_EQ(EINVAL, copy(*areas, {home + "/a"}, home + "/a/b", quiet).error);
    EXPECT_EQ(EINVAL, move(*areas, {home + "/a"}, home + "/a/b", quiet).error);
    fs::create_symlink(home + "/a/b", home + "/way-round");
    EXPECT_EQ(EINVAL, move(*areas, {home + "/a"}, home + "/way-round", quiet).error);
    // Nor what it's in out of the way for it.
    write(home + "/a/a", "inner");
    EXPECT_EQ(EINVAL, move(*areas, {home + "/a/a"}, home, answering(Choice::Replace)).error);
    EXPECT_EQ("inner", read(home + "/a/a"));
    EXPECT_EQ("c", read(home + "/a/b/c"));
}

TEST_F(FileOps, MovesHereAndToAnotherDrive) {
    write(home + "/a", "a");
    write(home + "/d/x/y", "y");
    fs::create_symlink("x", home + "/d/l");
    fs::create_directories(home + "/to");
    EXPECT_EQ(2u, move(*areas, {home + "/a", home + "/d"}, home + "/to", quiet).done);
    EXPECT_EQ("a", read(home + "/to/a"));
    EXPECT_FALSE(fs::exists(home + "/a"));
    const Outcome o = move(*areas, {home + "/to/a", home + "/to/d"}, other, quiet);
    EXPECT_EQ(2u, o.done) << errorText(o.error);
    EXPECT_EQ("a", read(other + "/a"));
    EXPECT_EQ("y", read(other + "/d/x/y"));
    EXPECT_EQ("x", fs::read_symlink(other + "/d/l"));
    EXPECT_EQ(0, count(home + "/to"));
    EXPECT_TRUE(nothingHalfDone(other));
    // Where it is already: nothing to do.
    EXPECT_EQ(1u, move(*areas, {other + "/a"}, other, quiet).done);
    EXPECT_EQ("a", read(other + "/a"));
}

TEST_F(FileOps, ATakenNameIsAskedAbout) {
    write(home + "/a.txt", "new");
    write(home + "/to/a.txt", "old");
    int asked = 0;
    EXPECT_EQ(1u, copy(*areas, {home + "/a.txt"}, home + "/to", answering(Choice::Skip, &asked)).skipped);
    EXPECT_EQ(1, asked);
    EXPECT_EQ("old", read(home + "/to/a.txt"));
    EXPECT_TRUE(copy(*areas, {home + "/a.txt"}, home + "/to", answering(Choice::Stop)).stopped);
    EXPECT_EQ(1u, copy(*areas, {home + "/a.txt"}, home + "/to", quiet).skipped);       // nobody to ask
    EXPECT_EQ(1u, copy(*areas, {home + "/a.txt"}, home + "/to", answering(Choice::KeepBoth)).done);
    EXPECT_EQ("old", read(home + "/to/a.txt"));
    EXPECT_EQ("new", read(home + "/to/a (2).txt"));
    EXPECT_EQ(1u, move(*areas, {home + "/a.txt"}, home + "/to", answering(Choice::Replace)).done);
    EXPECT_EQ("new", read(home + "/to/a.txt"));
    EXPECT_FALSE(fs::exists(home + "/a.txt"));
    const auto t = inTrash();                                        // the old one can come back
    ASSERT_EQ(1u, t.size());
    EXPECT_EQ("old", read(t[0].path));
    EXPECT_EQ(home + "/to/a.txt", t[0].origin);
    // Pasted where it was copied: another one, no question.
    asked = 0;
    EXPECT_EQ(1u, copy(*areas, {home + "/to/a.txt"}, home + "/to", answering(Choice::Stop, &asked)).done);
    EXPECT_EQ(0, asked);
    EXPECT_EQ("new", read(home + "/to/a (3).txt"));
}

TEST_F(FileOps, AFailedReplaceKeepsTheOldOne) {
    write(home + "/big", std::string(400'000, 'b'));
    write(other + "/big", "old");
    struct rlimit was{}, small{};
    ::getrlimit(RLIMIT_FSIZE, &was);
    small = {100'000, was.rlim_max};
    ::signal(SIGXFSZ, SIG_IGN);
    ::setrlimit(RLIMIT_FSIZE, &small);                               // (as a full drive would stop it)
    const Outcome c = copy(*areas, {home + "/big"}, other, answering(Choice::Replace));
    const Outcome m = move(*areas, {home + "/big"}, other, answering(Choice::Replace));
    ::setrlimit(RLIMIT_FSIZE, &was);
    EXPECT_EQ(1u, c.failed);
    if (twoDrives()) {
        EXPECT_EQ(1u, m.failed);
        EXPECT_EQ(400'000u, read(home + "/big").size());
        EXPECT_EQ("old", read(other + "/big"));
        EXPECT_TRUE(inTrash().empty());
    }
    EXPECT_TRUE(nothingHalfDone(other));
}

TEST_F(FileOps, StoppingLeavesNothingHalfDone) {
    for (int i = 0; i < 6; ++i) write(home + "/d/f" + std::to_string(i), std::string(2'000'000, 'x'));
    for (const bool moving : {false, true}) {
        if (moving && !twoDrives()) continue;
        std::atomic<bool> stop{false};
        Hooks h;
        h.stop = &stop;
        h.progress = [&](const Progress& p) { if (p.bytes > 5'000'000) stop = true; };
        const Outcome o = moving ? move(*areas, {home + "/d"}, other, h) : copy(*areas, {home + "/d"}, other, h);
        EXPECT_TRUE(o.stopped);
        EXPECT_EQ(0u, o.done);
        EXPECT_EQ(0, count(other));
        EXPECT_EQ(6, count(home + "/d"));
    }
}

TEST_F(FileOps, AMoveLeavesWhatChangedMeanwhile) {
    if (!twoDrives()) GTEST_SKIP() << "only one file system here";
    for (int i = 0; i < 3; ++i) write(home + "/d/f" + std::to_string(i), std::string(2'000'000, 'x'));
    bool once = false;
    Hooks h;
    h.progress = [&](const Progress& p) {
        if (p.bytes > 5'900'000 && !once) {
            once = true;
            write(home + "/d/came-late", "late");
            for (int i = 0; i < 3; ++i) std::ofstream(home + "/d/f" + std::to_string(i), std::ios::app) << "more";
        }
    };
    const Outcome o = move(*areas, {home + "/d"}, other, h);
    EXPECT_TRUE(once);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ("late", read(home + "/d/came-late"));                 // nothing written since is lost
    for (int i = 0; i < 3; ++i) EXPECT_EQ(2'000'004u, read(home + "/d/f" + std::to_string(i)).size()) << i;
    EXPECT_TRUE(nothingHalfDone(other));
}

TEST_F(FileOps, SocketsAreLeftAlone) {
    write(home + "/d/f", "f");
    const int s = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, (home + "/d/s").c_str(), sizeof(a.sun_path) - 1);
    ASSERT_EQ(0, ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)));
    ASSERT_EQ(0, ::mkfifo((home + "/d/pipe").c_str(), 0600));
    EXPECT_EQ(1u, copy(*areas, {home + "/d"}, other, quiet).done);   // (and doesn't wait on the pipe)
    EXPECT_EQ(1, count(other + "/d"));
    EXPECT_EQ(EFTYPE, copy(*areas, {home + "/d/pipe"}, other, quiet).error);
    if (twoDrives()) {
        EXPECT_EQ(EFTYPE, move(*areas, {home + "/d"}, other, answering(Choice::KeepBoth)).error);
        EXPECT_EQ(3, count(home + "/d"));
    }
    ::close(s);
}

TEST_F(FileOps, TrashAndBack) {
    write(home + "/docs/100% sure + 한글.txt", "one");
    write(home + "/docs/d/in", "two");
    write(other + "/o/f", "three");
    const std::string one = home + "/docs/100% sure + 한글.txt";
    EXPECT_EQ(3u, trash(*areas, {one, home + "/docs/d", other + "/o/f"}, quiet).done);
    EXPECT_FALSE(fs::exists(one));
    auto t = inTrash();
    ASSERT_EQ(3u, t.size());
    std::vector<std::string> paths;
    for (const auto& e : t) paths.push_back(e.path);
    write(one, "another");                                           // again, under the same name
    EXPECT_EQ(1u, trash(*areas, {one}, quiet).done);
    EXPECT_EQ(4u, inTrash().size());
    fs::remove_all(home + "/docs");                                  // the folder they were in is gone
    EXPECT_EQ(3u, restore(*areas, paths, quiet).done);
    EXPECT_EQ("one", read(one));
    EXPECT_EQ("two", read(home + "/docs/d/in"));
    EXPECT_EQ("three", read(other + "/o/f"));
    t = inTrash();
    ASSERT_EQ(1u, t.size());
    EXPECT_EQ("100% sure + 한글.txt", t[0].name);
    EXPECT_EQ(1u, restore(*areas, {t[0].path}, answering(Choice::Skip)).skipped);      // its place is taken
    EXPECT_EQ(1u, restore(*areas, {t[0].path}, answering(Choice::KeepBoth)).done);
    EXPECT_EQ("another", read(home + "/docs/100% sure + 한글 (2).txt"));
    EXPECT_TRUE(inTrash().empty());
    EXPECT_EQ(0, count(home + "/.local/share/Trash/info"));
}

TEST_F(FileOps, WhatCameToTheTrashSinceTheQuestionStays) {
    write(home + "/a", "a");
    write(home + "/b", "b");
    EXPECT_EQ(1u, trash(*areas, {home + "/a"}, quiet).done);
    std::vector<Entry> asked;
    EXPECT_EQ(0, listTrash(*areas, asked));
    ASSERT_EQ(1u, asked.size());
    const std::vector<std::string> only{asked[0].path, home + "/b"};
    EXPECT_EQ(1u, trash(*areas, {home + "/b"}, quiet).done);
    write(home + "/b", "another");                   // (not in the Trash: named or not, it isn't touched)
    const Outcome o = emptyTrash(*areas, quiet, &only);
    EXPECT_EQ(1u, o.done);
    EXPECT_EQ("1 item deleted.", say(Verb::Empty, o));
    std::vector<Entry> left;
    EXPECT_EQ(0, listTrash(*areas, left));
    ASSERT_EQ(1u, left.size());
    EXPECT_EQ("b", left[0].name);
    EXPECT_EQ("another", read(home + "/b"));
}

// Shift+Delete: gone for good, with what's in them, and not to the Trash. What a link
// points to stays; the Trash itself, a name that isn't one and a place outside aren't touched.
TEST_F(FileOps, DeletedForGood) {
    write(home + "/keep", "keep");
    write(home + "/d/sub/f", "f");
    write(home + "/one.txt", "1");
    fs::create_symlink(outside, home + "/d/out");
    write(other + "/x", "x");
    Outcome o = erase(*areas, {home + "/d", home + "/one.txt", other + "/x"}, quiet);
    EXPECT_EQ(3u, o.done) << errorText(o.error);
    EXPECT_EQ("3 items deleted.", say(Verb::Erase, o));
    EXPECT_FALSE(fs::exists(home + "/d"));
    EXPECT_FALSE(fs::exists(home + "/one.txt"));
    EXPECT_FALSE(fs::exists(other + "/x"));
    EXPECT_TRUE(fs::exists(outside));
    EXPECT_TRUE(inTrash().empty()) << "nothing went to the Trash";
    EXPECT_TRUE(o.changes.empty()) << "nothing to undo";
    EXPECT_EQ("keep", read(home + "/keep"));

    write(home + "/t", "t");
    ASSERT_EQ(1u, trash(*areas, {home + "/t"}, quiet).done);
    const auto t = inTrash();
    ASSERT_EQ(1u, t.size());
    o = erase(*areas, {t[0].path, home + "/.local/share/Trash", home + "/..", outside}, quiet);
    EXPECT_EQ(0u, o.done);
    EXPECT_EQ(4u, o.failed);
    EXPECT_EQ(1u, inTrash().size());
    EXPECT_TRUE(fs::exists(outside));
}

TEST_F(FileOps, OnlyTheTrashIsEmptied) {
    write(home + "/keep", "keep");
    write(home + "/d/sub/f", "f");
    fs::create_symlink(outside, home + "/d/out");
    fs::permissions(home + "/d/sub", fs::perms::owner_read | fs::perms::owner_exec);   // can't be written in
    write(other + "/x", "x");
    EXPECT_EQ(2u, trash(*areas, {home + "/d", other + "/x"}, quiet).done);
    const Outcome o = emptyTrash(*areas, quiet);
    EXPECT_EQ(2u, o.done) << errorText(o.error);
    EXPECT_EQ("The Trash is empty.", say(Verb::Empty, o));
    EXPECT_TRUE(inTrash().empty());
    EXPECT_EQ("keep", read(home + "/keep"));
    EXPECT_EQ(0u, emptyTrash(*areas, quiet).failed);
}

TEST_F(FileOps, ANoteInTheTrashCantSendThingsAstray) {
    write(home + "/a", "a");
    ASSERT_EQ(1u, trash(*areas, {home + "/a"}, quiet).done);
    const std::string info = home + "/.local/share/Trash/info/a.trashinfo", file = home + "/.local/share/Trash/files/a";
    for (const std::string& p : {outside + "/a", home + "/../x", std::string("/etc/a"), std::string("a"), std::string(""), home + "/.local/share/Trash/files/b"}) {
        std::ofstream(info) << "[Trash Info]\nPath=" << p << "\n";
        EXPECT_EQ(1u, restore(*areas, {file}, quiet).failed) << p;
        EXPECT_EQ("a", read(file));
    }
    EXPECT_EQ(1u, restore(*areas, {home + "/not-in-the-trash"}, quiet).failed);
    // What's in the Trash is put back or deleted, not moved about in it.
    EXPECT_EQ(1u, move(*areas, {file}, home, quiet).failed);
    EXPECT_EQ(1u, trash(*areas, {file}, quiet).failed);
    write(home + "/b", "b");
    EXPECT_EQ(1u, copy(*areas, {home + "/b"}, home + "/.local/share/Trash/files", quiet).failed);
    EXPECT_EQ(1u, copy(*areas, {file}, home, quiet).done);          // (a copy out of it is fine)
}

TEST_F(FileOps, SomebodyElsesTrashFolderIsntUsed) {
    fs::create_directory(other + "/.Trash-" + std::to_string(::getuid()));
    fs::permissions(other + "/.Trash-" + std::to_string(::getuid()), fs::perms::all);  // anyone could get at it
    write(other + "/x", "x");
    if (twoDrives()) EXPECT_EQ(EPERM, trash(*areas, {other + "/x"}, quiet).error);
    if (twoDrives()) EXPECT_EQ("x", read(other + "/x"));
}

TEST_F(FileOps, RenamesAndMakesFolders) {
    write(home + "/a", "a");
    write(home + "/b", "b");
    EXPECT_EQ(EEXIST, rename(*areas, home + "/a", "b"));
    EXPECT_EQ("b", read(home + "/b"));
    EXPECT_EQ(0, rename(*areas, home + "/a", "c: 새 이름?"));
    EXPECT_EQ("a", read(home + "/c: 새 이름?"));
    EXPECT_EQ(0, rename(*areas, home + "/b", "b"));
    EXPECT_EQ(ENAMETOOLONG, rename(*areas, home + "/b", std::string(256, 'x')));
    EXPECT_EQ(ENOENT, rename(*areas, home + "/gone", "x"));
    ::link((home + "/b").c_str(), (home + "/same").c_str());        // one file, two names: both stay
    EXPECT_EQ(EEXIST, rename(*areas, home + "/b", "same"));
    for (const char* want : {"New Folder", "New Folder (2)", "New Folder (3)"}) {
        std::string n = "New Folder";
        EXPECT_EQ(0, makeFolder(*areas, home, n));
        EXPECT_EQ(want, n);
    }
}

TEST_F(FileOps, AReadOnlyPlaceIsOnlyRead) {
    write(outside + "x/snap/me/f", "then");
    write(outside + "x/snap/them/f", "theirs");
    const std::string snaps = outside + "x";
    const Areas with(home, {{snaps, false, "/me"}});
    std::vector<Entry> e;
    EXPECT_EQ(0, list(with, snaps, e));
    EXPECT_EQ(0, list(with, snaps + "/snap/me", e));
    EXPECT_NE(0, list(with, snaps + "/snap", e));
    EXPECT_NE(0, list(with, snaps + "/snap/them", e));
    EXPECT_EQ(1u, copy(with, {snaps + "/snap/me/f"}, home, quiet).done);
    EXPECT_EQ("then", read(home + "/f"));
    EXPECT_EQ(1u, copy(with, {snaps + "/snap/them/f"}, home, quiet).failed);
    EXPECT_EQ(EROFS, move(with, {snaps + "/snap/me/f"}, home, quiet).error);
    EXPECT_EQ(EROFS, trash(with, {snaps + "/snap/me/f"}, quiet).error);
    EXPECT_EQ(EROFS, copy(with, {home + "/f"}, snaps + "/snap/me", quiet).error);
    EXPECT_EQ(EROFS, rename(with, snaps + "/snap/me/f", "g"));
    fs::remove_all(snaps);
}

// One who administers the computer looks at all of it, and changes only what's theirs.
TEST_F(FileOps, AllOfTheComputerIsOnlyRead) {
    write(home + "/a", "a");
    const Areas with(home, {{"/", true, {}}});                  // (asked for as one to be changed: it isn't)
    std::vector<Entry> e;
    EXPECT_EQ(0, list(with, "/", e));
    EXPECT_TRUE(std::any_of(e.begin(), e.end(), [](const Entry& x) { return x.name == "etc" && x.kind == Kind::Folder; }));
    e.clear();
    EXPECT_EQ(0, list(with, "/etc", e));
    EXPECT_FALSE(e.empty());
    e.clear();
    EXPECT_EQ(0, list(with, outside, e));                        // outside the home folder
    EXPECT_EQ(1u, e.size());
    EXPECT_TRUE(with.covers("/etc"));
    EXPECT_FALSE(areas->covers("/etc"));
    EXPECT_TRUE(areas->covers(home));
    // Nothing there is changed: not made, renamed, moved, put in the Trash or copied to.
    std::string n = "new";
    EXPECT_EQ(EROFS, makeFolder(with, outside, n));
    EXPECT_EQ(EROFS, makeFile(with, outside, n));
    EXPECT_EQ(EROFS, rename(with, outside + "/secret", "x"));
    EXPECT_EQ(EROFS, move(with, {outside + "/secret"}, home, quiet).error);
    EXPECT_EQ(EROFS, trash(with, {outside + "/secret"}, quiet).error);
    EXPECT_EQ(EROFS, erase(with, {outside + "/secret"}, quiet).error);
    EXPECT_EQ(EROFS, copy(with, {home + "/a"}, outside, quiet).error);
    EXPECT_EQ(EROFS, copy(with, {home + "/a"}, "/", quiet).error);
    // A copy from there comes, and the home folder is as it was: changed as ever.
    EXPECT_EQ(1u, copy(with, {outside + "/secret"}, home, quiet).done);
    EXPECT_EQ("secret", read(home + "/secret"));
    EXPECT_EQ(0, rename(with, home + "/a", "b"));
    EXPECT_EQ(1u, trash(with, {home + "/b"}, quiet).done);
    // What the account itself may not read stays unread.
    if (::geteuid() != 0) {
        fs::create_directories(outside + "/shut");
        fs::permissions(outside + "/shut", fs::perms::none);
        e.clear();
        EXPECT_EQ(EACCES, list(with, outside + "/shut", e));
        EXPECT_TRUE(with.covers(outside + "/shut"));
        fs::permissions(outside + "/shut", fs::perms::owner_all);
        fs::remove(outside + "/shut");
    }
    EXPECT_EQ(1u, emptyTrash(with, quiet).done);
}

// ── Undoing ──────────────────────────────────────────────────────────────────

TEST_F(FileOps, HiddenNamesAreListedWhenAsked) {
    write(home + "/.profile", "");
    write(home + "/.fbx-part-1-1", "");
    write(home + "/a", "");
    std::vector<Entry> some, all;
    EXPECT_EQ(0, list(*areas, home, some));
    EXPECT_EQ(0, list(*areas, home, all, true));
    ASSERT_EQ(1u, some.size());
    ASSERT_EQ(2u, all.size());
    EXPECT_EQ(".profile", all[0].name);
}

TEST_F(FileOps, UndoesANameAndANewFolder) {
    write(home + "/a", "a");
    std::vector<Change> c;
    EXPECT_EQ(0, fileops::rename(*areas, home + "/a", "b", &c));
    ASSERT_EQ(1u, c.size());
    EXPECT_EQ(1u, undo(*areas, c, quiet).done);
    EXPECT_TRUE(c.empty());
    EXPECT_EQ("a", read(home + "/a"));
    EXPECT_FALSE(fs::exists(home + "/b"));

    EXPECT_EQ(0, fileops::rename(*areas, home + "/a", "b", &c));          // its old place is taken
    write(home + "/a", "another");
    Outcome o = undo(*areas, c, quiet);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ(EEXIST, o.error);
    EXPECT_EQ("another", read(home + "/a"));
    EXPECT_EQ("a", read(home + "/b"));
    ASSERT_EQ(1u, c.size());                                               // and again when it's free
    fs::remove(home + "/a");
    EXPECT_EQ(1u, undo(*areas, c, quiet).done);
    EXPECT_EQ("a", read(home + "/a"));

    EXPECT_EQ(0, fileops::rename(*areas, home + "/a", "b", &c));          // another file has its name now
    fs::remove(home + "/b");
    write(home + "/b", "somebody else's");
    o = undo(*areas, c, quiet);
    EXPECT_EQ(0u, o.done);
    EXPECT_EQ("somebody else's", read(home + "/b"));
    c.clear();

    std::string name = "New Folder";
    EXPECT_EQ(0, makeFolder(*areas, home, name, &c));
    write(home + "/New Folder/kept", "kept");
    EXPECT_EQ(1u, undo(*areas, c, quiet).failed);
    EXPECT_EQ("kept", read(home + "/New Folder/kept"));
    fs::remove(home + "/New Folder/kept");
    EXPECT_EQ(1u, undo(*areas, c, quiet).done);
    EXPECT_FALSE(fs::exists(home + "/New Folder"));
}

TEST_F(FileOps, UndoesACopyIntoTheTrash) {
    write(home + "/a", "a");
    write(home + "/d/x/y", "y");
    Outcome o = copy(*areas, {home + "/a", home + "/d"}, other, quiet);
    ASSERT_EQ(2u, o.changes.size());
    EXPECT_EQ(2u, undo(*areas, o.changes, quiet).done);
    EXPECT_FALSE(fs::exists(other + "/a"));
    EXPECT_FALSE(fs::exists(other + "/d"));
    EXPECT_EQ("a", read(home + "/a"));
    EXPECT_EQ("y", read(home + "/d/x/y"));
    EXPECT_EQ(2u, inTrash().size());                                       // never deleted

    // Changed since, also deep inside and with its old date put back: it stays.
    o = copy(*areas, {home + "/a", home + "/d"}, other, quiet);
    const auto date = fs::last_write_time(other + "/d/x/y");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    write(other + "/d/x/y", "z");
    fs::last_write_time(other + "/d/x/y", date);
    write(other + "/a", "more than it was");
    const Outcome u = undo(*areas, o.changes, quiet);
    EXPECT_EQ(2u, u.failed);
    EXPECT_EQ(ESTALE, u.error);
    EXPECT_EQ("z", read(other + "/d/x/y"));
    EXPECT_EQ("more than it was", read(other + "/a"));
}

TEST_F(FileOps, UndoesAMoveAndTheTrash) {
    write(home + "/a", "a");
    write(home + "/d/x/y", "y");
    fs::create_directories(home + "/to");
    for (const std::string& to : {home + "/to", other}) {                  // here, and on another drive
        Outcome o = move(*areas, {home + "/a", home + "/d"}, to, quiet);
        EXPECT_EQ(2u, o.changes.size());
        EXPECT_EQ(2u, undo(*areas, o.changes, quiet).done) << to;
        EXPECT_EQ("a", read(home + "/a"));
        EXPECT_EQ("y", read(home + "/d/x/y"));
        EXPECT_EQ(0, count(to));
    }
    Outcome t = trash(*areas, {home + "/a", home + "/d"}, quiet);
    EXPECT_EQ(2u, t.changes.size());
    EXPECT_EQ(2u, inTrash().size());
    EXPECT_EQ(2u, undo(*areas, t.changes, quiet).done);
    EXPECT_TRUE(inTrash().empty());
    EXPECT_EQ("a", read(home + "/a"));
    EXPECT_EQ("y", read(home + "/d/x/y"));
    // Deleted from the Trash, and another one there by the same name: not that one.
    t = trash(*areas, {home + "/a"}, quiet);
    EXPECT_EQ(1u, emptyTrash(*areas, quiet).done);
    write(home + "/a", "another");
    (void)trash(*areas, {home + "/a"}, quiet);
    EXPECT_EQ(1u, undo(*areas, t.changes, quiet).failed);
    EXPECT_FALSE(fs::exists(home + "/a"));
}

TEST_F(FileOps, UndoesAReplacing) {
    write(home + "/a", "new");
    write(home + "/to/a", "old");
    for (const bool moving : {false, true}) {
        Outcome o = moving ? move(*areas, {home + "/a"}, home + "/to", answering(Choice::Replace))
                           : copy(*areas, {home + "/a"}, home + "/to", answering(Choice::Replace));
        EXPECT_EQ("new", read(home + "/to/a"));
        const Outcome u = undo(*areas, o.changes, quiet);
        EXPECT_EQ(1u, u.done) << errorText(u.error);
        EXPECT_EQ(0u, u.failed);
        EXPECT_EQ("old", read(home + "/to/a"));
        EXPECT_EQ("new", read(home + "/a"));
    }
    // The new one can't go: the old one waits in the Trash.
    Outcome o = copy(*areas, {home + "/a"}, home + "/to", answering(Choice::Replace));
    write(home + "/to/a", "worked on since");
    const Outcome u = undo(*areas, o.changes, quiet);
    EXPECT_EQ(1u, u.failed);
    EXPECT_EQ(2u, o.changes.size());
    EXPECT_EQ("worked on since", read(home + "/to/a"));
    const auto t = inTrash();
    EXPECT_EQ(1, std::count_if(t.begin(), t.end(), [](const Entry& e) { return read(e.path) == "old"; }));
}

TEST(FileOpsNames, SaysWhatWasUndone) {
    Outcome o;
    EXPECT_EQ("There's nothing to undo.", sayUndone(Change::What::Moved, o));
    o.done = 1;
    EXPECT_EQ("Undone: the copy is in the Trash.", sayUndone(Change::What::Copied, o));
    o.done = 3;
    EXPECT_EQ("Undone: 3 items moved back.", sayUndone(Change::What::Moved, o));
    o = {};
    o.failed = 1;
    o.failed_name = "a";
    o.error = ESTALE;
    EXPECT_EQ("“a” stays as it is. It has changed since.", sayUndone(Change::What::Renamed, o));
}

TEST(FileOpsNames, Numbered) {
    EXPECT_EQ("a (2).txt", numbered("a.txt", 2, false));
    EXPECT_EQ("a (2).tar.gz", numbered("a.tar.gz", 2, false));
    EXPECT_EQ("v1.2 (2)", numbered("v1.2", 2, true));
    EXPECT_EQ(".profile (2)", numbered(".profile", 2, false));
    const std::string longest = numbered(std::string(84, 'x') + [] { std::string s; for (int i = 0; i < 57; ++i) s += "한"; return s; }(), 9999, true);
    EXPECT_LE(longest.size(), 255u);
    EXPECT_TRUE(longest.ends_with("한 (9999)"));
    for (const std::string& s : {std::string("/a b/%41/한글\n"), std::string("+&=#?")}) EXPECT_EQ(s, percentDecode(percentEncode(s)));
    EXPECT_EQ("%4", percentDecode("%4"));
    EXPECT_EQ("%zz", percentDecode("%zz"));
}

TEST(FileOpsNames, Says) {
    EXPECT_EQ("1 item copied.", say(Verb::Copy, {.done = 1}));
    EXPECT_EQ("2 items moved to the Trash.", say(Verb::Trash, {.done = 2}));
    EXPECT_EQ("“a” couldn't be moved. There isn't enough room.", say(Verb::Move, {.failed = 1, .failed_name = "a", .error = ENOSPC}));
    EXPECT_EQ("3 items copied. 2 items couldn't be copied. “a”: You aren't allowed to do that there.",
              say(Verb::Copy, {.done = 3, .failed = 2, .failed_name = "a", .error = EACCES}));
    EXPECT_EQ("Stopped.", say(Verb::Copy, {.stopped = true}));
}

// #39: the desktop's "New Text Document", and the small pictures of photos on it.
TEST_F(FileOps, AnEmptyFileIsMadeWithAFreeName) {
    for (const char* want : {"New Text Document.txt", "New Text Document (2).txt", "New Text Document (3).txt"}) {
        std::string n = "New Text Document.txt";
        EXPECT_EQ(0, makeFile(*areas, home, n));
        EXPECT_EQ(want, n);
        EXPECT_EQ("", read(home + "/" + n));
    }
    for (const char* bad : {"", ".", "..", "a/b"}) {
        std::string n = bad;
        EXPECT_NE(0, makeFile(*areas, home, n)) << bad;
    }
    std::string n = "x.txt";
    EXPECT_NE(0, makeFile(*areas, outside, n));                     // not outside the areas
    EXPECT_FALSE(fs::exists(outside + "/x.txt"));
    ::symlink(outside.c_str(), (home + "/out").c_str());
    EXPECT_NE(0, makeFile(*areas, home + "/out", n));               // nor through a link
}

TEST_F(FileOps, APictureIsReadOnlyIfItIsOne) {
    std::string png = "\x89PNG\r\n\x1a\n";
    png += std::string(32, 'x');
    write(home + "/a.png", png);
    std::string got;
    EXPECT_EQ(0, readPicture(*areas, home + "/a.png", got));
    EXPECT_EQ(png, got);
    write(home + "/b.jpg", std::string("\xff\xd8\xff") + std::string(20, 'y'));
    EXPECT_EQ(0, readPicture(*areas, home + "/b.jpg", got));
    write(home + "/not.png", "just some text, called a picture");
    EXPECT_EQ(EFTYPE, readPicture(*areas, home + "/not.png", got));
    EXPECT_TRUE(got.empty());
    write(home + "/tiny.png", "\x89PNG");
    EXPECT_NE(0, readPicture(*areas, home + "/tiny.png", got));
    fs::create_directories(home + "/folder.png");
    EXPECT_NE(0, readPicture(*areas, home + "/folder.png", got));
    write(outside + "/c.png", png);
    EXPECT_NE(0, readPicture(*areas, outside + "/c.png", got));     // not outside the areas
    ::symlink((outside + "/c.png").c_str(), (home + "/link.png").c_str());
    EXPECT_NE(0, readPicture(*areas, home + "/link.png", got));     // nor a link out
    fs::remove(outside + "/c.png");
}
