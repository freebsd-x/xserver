// Which files an app gets back in the next session: those the person opened in it, no others.
#include "xserver/open_files.h"

#include <gtest/gtest.h>

using fbx::xserver::OpenFiles;
using namespace std::chrono_literals;

namespace {
const std::string kEditor = "com.freebsdx.texteditor", kPictures = "com.freebsdx.imageviewer";
const OpenFiles::Clock::time_point kNow = OpenFiles::Clock::now();
}  // namespace

TEST(OpenFiles, KeepsWhatWasOpenedInTheAppAndNothingElse) {
    OpenFiles f;
    f.given(kEditor, "/home/me/a.txt");
    f.given("com.other", "/home/me/b.txt");
    f.now(1, kEditor, {"/home/me/a.txt", "/home/me/b.txt", "/home/me/.ssh/id_ed25519", "/etc/passwd"}, {});
    EXPECT_EQ(f.text(), "com.freebsdx.texteditor\t/home/me/a.txt\n");
    f.now(1, kEditor, {}, {});                         // closed again
    EXPECT_EQ(f.text(), "");
}

TEST(OpenFiles, APathIsOneNobodyCanReadTwoWays) {
    for (const char* bad : {"", "a.txt", "/home/me/../you/a", "/home//me", "/a\tb", "/a\nb", "/./a"}) EXPECT_FALSE(OpenFiles::sound(bad)) << bad;
    for (const char* good : {"/", "/home/me/a b.txt", "/home/me/메모.txt", "/tmp/..a"}) EXPECT_TRUE(OpenFiles::sound(good)) << good;
    EXPECT_FALSE(OpenFiles::sound("/" + std::string(2000, 'a')));
}

TEST(OpenFiles, PicturesBesideTheOneItWasStartedWith) {
    OpenFiles f;
    f.given(kPictures, "/home/me/Pictures/1.png", true);
    f.given(kPictures, "/home/me/Picked/1.png");       // (picked: that file alone)
    const OpenFiles::May beside{.beside = true};
    f.now(1, kPictures, {"/home/me/Pictures/2.png"}, beside);
    EXPECT_EQ(f.text(), "com.freebsdx.imageviewer\t/home/me/Pictures/2.png\n");
    f.now(1, kPictures, {"/home/me/Picked/2.png"}, beside);
    EXPECT_EQ(f.text(), "");
    f.now(1, kPictures, {"/home/me/Pictures/more/3.png"}, beside);
    EXPECT_EQ(f.text(), "");
    f.now(1, kPictures, {"/home/me/Pictures/2.png"}, {});
    EXPECT_EQ(f.text(), "");
}

TEST(OpenFiles, AFolderThePersonGaveAndFilesAnywhere) {
    OpenFiles f;
    f.now(1, kPictures, {"/home/me/Videos/a/b.mkv", "/home/me/Videos2/c.mkv"}, {.folder = "/home/me/Videos"});
    f.now(2, "com.freebsdx.files", {"/media/stick"}, {.anywhere = true});
    EXPECT_EQ(f.text(), "com.freebsdx.imageviewer\t/home/me/Videos/a/b.mkv\ncom.freebsdx.files\t/media/stick\n");
}

TEST(OpenFiles, OneThatEndedCountsForAWhile) {
    OpenFiles f;
    f.given(kEditor, "/a");
    f.now(1, kEditor, {"/a"}, {});
    f.now(2, kEditor, {"/a"}, {});
    f.ended(1, kNow);
    f.ended(1, kNow + 15s);                            // (already ended)
    f.second(kNow + 19s);
    EXPECT_EQ(OpenFiles::read(f.text()).size(), 2u);   // the end of a session: both come back
    f.second(kNow + 20s);
    EXPECT_EQ(OpenFiles::read(f.text()).size(), 1u);   // closed by the person
}

TEST(OpenFiles, TheLastSessionIsKeptUntilItsAskedForAndGivenOnce) {
    OpenFiles f;
    f.begin("com.a\t/1\t/2\ncom.b\t/3\n");
    f.given("com.c", "/4");
    f.now(1, "com.c", {"/4"}, {});                     // (an app that starts before the shell asks)
    EXPECT_EQ(f.text(), "com.a\t/1\t/2\ncom.b\t/3\ncom.c\t/4\n");
    const auto last = f.last();
    ASSERT_EQ(last.size(), 2u);
    EXPECT_EQ(last[0], (OpenFiles::Program{"com.a", {"/1", "/2"}}));
    EXPECT_TRUE(f.last().empty());
    EXPECT_EQ(f.text(), "com.c\t/4\n");                // one that ends the desktop isn't opened for ever
}

TEST(OpenFiles, ADamagedListGivesWhatIsWholeInIt) {
    EXPECT_TRUE(OpenFiles::read("").empty());
    EXPECT_TRUE(OpenFiles::read("\n\t\n\t/a\ncom.a\ncom.a\t\ncom.a\tb\n").empty());
    const auto some = OpenFiles::read("com.a\t../x\t/ok\ncom.b\t/cut");
    ASSERT_EQ(some.size(), 2u);
    EXPECT_EQ(some[0].files, std::vector<std::string>{"/ok"});
    std::string many = "com.a";
    for (int i = 0; i < 100; ++i) many += "\t/" + std::to_string(i);
    EXPECT_EQ(OpenFiles::read(many)[0].files.size(), OpenFiles::kMostFiles);
}
