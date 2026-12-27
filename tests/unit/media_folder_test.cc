// The folder the user lets a player read: which ones may be chosen, and that what the app
// is given reads, and reads only that folder.
#include "xserver/media_folder_service.h"

#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using fbx::xserver::MediaFolders;

namespace fbx::xserver { bool SendToShell(const shared::XBusMessage&) { return false; } }

namespace {
struct MediaFolder : ::testing::Test {
    std::string top, home;
    void SetUp() override {
        char t[] = "/tmp/fbx-mediafolder.XXXXXX";
        top = fs::canonical(::mkdtemp(t)).string();
        home = top + "/home";
        fs::create_directories(home + "/Music/Album");
        fs::create_directories(home + "/.ssh/deep");
        fs::create_directories(top + "/stick/Films");
        std::ofstream(home + "/Music/a.flac") << "sound";
        std::ofstream(home + "/Music/Album/b.flac") << "more";
        std::ofstream(home + "/secret.txt") << "secret";
        fs::create_symlink(home + "/secret.txt", home + "/Music/abs.flac");
        fs::create_symlink("../secret.txt", home + "/Music/rel.flac");
        fs::create_symlink(home + "/.ssh", home + "/keys");
    }
    void TearDown() override { fs::remove_all(top); }
    std::string ok(const std::string& p, std::vector<std::string> drives = {}) {
        std::string why;
        const std::string r = MediaFolders::allowed(p, home, drives, why);
        EXPECT_EQ(r.empty(), !why.empty());
        return r;
    }
};
}  // namespace

TEST_F(MediaFolder, OnlyOrdinaryFoldersCanBeChosen) {
    EXPECT_EQ(home + "/Music", ok(home + "/Music"));
    EXPECT_EQ(home + "/Music/Album", ok(home + "/Music/Album/../Album/"));
    EXPECT_EQ("", ok(home));                       // all that's theirs
    EXPECT_EQ("", ok(home + "/Music/.."));
    EXPECT_EQ("", ok(home + "/.ssh"));
    EXPECT_EQ("", ok(home + "/.ssh/deep"));
    EXPECT_EQ("", ok(home + "/keys"));             // a link to a hidden one
    EXPECT_EQ("", ok(home + "/secret.txt"));
    EXPECT_EQ("", ok(home + "/gone"));
    EXPECT_EQ("", ok("/"));
    EXPECT_EQ("", ok("/etc"));
    EXPECT_EQ("", ok("/tmp"));
    EXPECT_EQ("", ok(""));
}

TEST_F(MediaFolder, ADriveMayBeChosenWhole) {
    // (the test's own folder is in /tmp: /usr/share stands for a drive)
    EXPECT_EQ("", ok("/usr/share"));
    EXPECT_EQ("/usr/share", ok("/usr/share", {"/usr/share"}));
    EXPECT_EQ("", ok("/usr/share", {"/"}));
}

TEST_F(MediaFolder, WhatIsGivenReadsAndNothingElse) {
    std::string why;
    const auto dir = MediaFolders::open(home + "/Music", why);
    ASSERT_TRUE(dir.isValid()) << why;
    const fbx::xserver::UniqueFd a(::openat(dir.get(), "a.flac", O_RDONLY | O_CLOEXEC));
    ASSERT_TRUE(a.isValid());
    char buf[16];
    EXPECT_EQ(5, ::read(a.get(), buf, sizeof(buf)));
    EXPECT_TRUE(fbx::xserver::UniqueFd(::openat(dir.get(), "Album/b.flac", O_RDONLY)).isValid());

    EXPECT_EQ(-1, ::openat(dir.get(), "a.flac", O_RDWR));
    EXPECT_EQ(-1, ::openat(dir.get(), "a.flac", O_WRONLY | O_TRUNC));
    EXPECT_EQ(-1, ::openat(dir.get(), "new.flac", O_WRONLY | O_CREAT, 0600));
    EXPECT_EQ(-1, ::unlinkat(dir.get(), "a.flac", 0));
    EXPECT_EQ(-1, ::renameat(dir.get(), "a.flac", dir.get(), "z.flac"));
    EXPECT_EQ(-1, ::mkdirat(dir.get(), "new", 0700));
    EXPECT_EQ(-1, ::fchmodat(dir.get(), "a.flac", 0777, 0));
    EXPECT_EQ(-1, ::fchmod(a.get(), 0777));
    EXPECT_EQ(-1, ::ftruncate(a.get(), 0));

    EXPECT_EQ(-1, ::openat(dir.get(), "../secret.txt", O_RDONLY));
    EXPECT_EQ(-1, ::openat(dir.get(), "Album/../../secret.txt", O_RDONLY));
    EXPECT_EQ(-1, ::openat(dir.get(), "abs.flac", O_RDONLY));
    EXPECT_EQ(-1, ::openat(dir.get(), "rel.flac", O_RDONLY));
    // ("/etc/passwd" names no folder: that's the app's sandbox's to refuse.)
    EXPECT_EQ(5u, fs::file_size(home + "/Music/a.flac"));
}

TEST_F(MediaFolder, CodesIsWrittenInAndNothingOutsideIt) {
    std::string why;
    const auto dir = MediaFolders::open(home + "/Music", why, true);
    ASSERT_TRUE(dir.isValid()) << why;
    // A file saved as an editor saves it: beside the old one, then in its place.
    {
        const fbx::xserver::UniqueFd made(::openat(dir.get(), ".a.new", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        ASSERT_TRUE(made.isValid()) << std::strerror(errno);
        EXPECT_EQ(3, ::write(made.get(), "new", 3));
        EXPECT_EQ(0, ::fchmod(made.get(), 0644));
        EXPECT_EQ(0, ::fsync(made.get()));
    }
    EXPECT_EQ(0, ::renameat(dir.get(), ".a.new", dir.get(), "a.flac"));
    EXPECT_EQ(3u, fs::file_size(home + "/Music/a.flac"));
    EXPECT_EQ(0, ::mkdirat(dir.get(), "src", 0755));
    EXPECT_TRUE(fbx::xserver::UniqueFd(::openat(dir.get(), "src/main.cc", O_RDWR | O_CREAT | O_TRUNC, 0644)).isValid());
    EXPECT_EQ(0, ::unlinkat(dir.get(), "src/main.cc", 0));
    EXPECT_EQ(0, ::unlinkat(dir.get(), "src", AT_REMOVEDIR));

    EXPECT_EQ(-1, ::openat(dir.get(), "../secret.txt", O_RDWR));
    EXPECT_EQ(-1, ::openat(dir.get(), "../made.txt", O_WRONLY | O_CREAT, 0600));
    EXPECT_EQ(-1, ::openat(dir.get(), "abs.flac", O_WRONLY));
    EXPECT_EQ(-1, ::openat(dir.get(), "rel.flac", O_WRONLY));
    EXPECT_EQ(-1, ::renameat(dir.get(), "a.flac", dir.get(), "../out.flac"));
    EXPECT_EQ(-1, ::unlinkat(dir.get(), "../secret.txt", 0));
    EXPECT_FALSE(fs::exists(home + "/made.txt"));
}

TEST_F(MediaFolder, ItsListingReads) {
    std::string why;
    const auto dir = MediaFolders::open(home + "/Music", why);
    const int fd = ::openat(dir.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    DIR* d = ::fdopendir(fd);
    ASSERT_NE(nullptr, d);
    int n = 0;
    while (const dirent* e = ::readdir(d)) n += e->d_name[0] != '.';
    ::closedir(d);
    EXPECT_EQ(4, n);
}

TEST_F(MediaFolder, RememberedUntilTakenBack) {
    const std::string file = home + "/.config/x/media-folders";
    MediaFolders m(file);
    EXPECT_EQ("", m.get("musicplayer"));
    EXPECT_TRUE(m.set("musicplayer", home + "/Music"));
    EXPECT_TRUE(m.set("videoplayer", "/media/stick/영화"));
    EXPECT_FALSE(m.set("videoplayer", "/a\nmusicplayer\t/"));
    MediaFolders again(file);
    EXPECT_EQ(home + "/Music", again.get("musicplayer"));
    EXPECT_EQ(2u, again.list().size());
    EXPECT_TRUE(again.set("musicplayer", ""));
    EXPECT_EQ("", MediaFolders(file).get("musicplayer"));
    EXPECT_EQ("/media/stick/영화", MediaFolders(file).get("videoplayer"));
    struct stat st{};
    ASSERT_EQ(0, ::stat(file.c_str(), &st));
    EXPECT_EQ(0600u, st.st_mode & 0777);
}
