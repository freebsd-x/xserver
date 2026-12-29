// Phones and cameras in Files (media_ops.h), with xmtp's made-up one: a folder served over
// MTP. XMTP says where xmtp is.
#include "xserver/media_ops.h"

#include <unistd.h>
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
    std::ofstream(path) << text;
}
std::string read(const std::string& path) {
    std::ifstream f(path);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

struct Phones : ::testing::Test {
    std::string top, home, on_disk, phone;       // `on_disk`: what the phone has; `phone`: where Files shows it
    std::unique_ptr<fileops::Areas> areas;
    fileops::Hooks replace;

    void SetUp() override {
        char t[] = "/tmp/fbx-phones-XXXXXX";
        top = fs::canonical(::mkdtemp(t)).string();
        home = top + "/home";
        on_disk = top + "/device/Storage";
        phone = top + "/media/Phone";
        fs::create_directories(home);
        fs::create_directories(on_disk);
        ::setenv("HOME", home.c_str(), 1);
        areas = std::make_unique<fileops::Areas>(home, std::vector<fileops::Area>{});
        replace.ask = [](const std::string&, bool) { return Choice::Replace; };
        ASSERT_EQ(0, mediaops::open(phone, {"fake", top + "/device"}));
    }
    void TearDown() override {
        mediaops::closeAll();
        std::error_code e;
        fs::remove_all(top, e);
    }
    std::vector<fileops::Entry> trashed() {
        std::vector<fileops::Entry> in;
        EXPECT_EQ(0, fileops::listTrash(*areas, in));
        return in;
    }
};

TEST_F(Phones, WhatsReplacedThereIsInTheTrashHere) {
    write(on_disk + "/memo.txt", "the old one");
    write(home + "/memo.txt", "new");
    const auto o = mediaops::copy(*areas, {home + "/memo.txt"}, phone + "/Storage", replace, false);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ("new", read(on_disk + "/memo.txt"));
    EXPECT_EQ("new", read(home + "/memo.txt")) << "the home folder's own has that name too";
    const auto in = trashed();
    ASSERT_EQ(1u, in.size());
    EXPECT_EQ("the old one", read(in[0].path));
}

TEST_F(Phones, WhatsReplacedIsntLostWhenTheNewOneCantGoThere) {
    write(on_disk + "/album/a.jpg", "a photo");
    write(home + "/album/b.jpg", "b");
    fs::create_symlink("/etc/passwd", home + "/album/c");        // (a link can't go to a phone)
    const auto o = mediaops::copy(*areas, {home + "/album"}, phone + "/Storage", replace, false);
    EXPECT_EQ(1u, o.failed);
    const auto in = trashed();
    ASSERT_EQ(1u, in.size());
    EXPECT_EQ("a photo", read(in[0].path + "/a.jpg"));
}

TEST_F(Phones, WhatCantBeKeptIsntReplaced) {
    // (root writes to a folder whatever its permissions say: as CI's VM runs, nothing here
    // "can't be kept".)
    if (::geteuid() == 0) GTEST_SKIP();
    write(on_disk + "/memo.txt", "the old one");
    write(home + "/in/memo.txt", "new");
    fs::permissions(home, fs::perms::owner_read | fs::perms::owner_exec);
    const auto o = mediaops::copy(*areas, {home + "/in/memo.txt"}, phone + "/Storage", replace, false);
    fs::permissions(home, fs::perms::owner_all);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ("the old one", read(on_disk + "/memo.txt"));
}

TEST_F(Phones, MovedFromThereItsGoneThere) {
    write(on_disk + "/DCIM/a.jpg", "a photo");
    write(on_disk + "/DCIM/sub/b.jpg", "another");
    const auto o = mediaops::copy(*areas, {phone + "/Storage/DCIM"}, home, {}, true);
    EXPECT_EQ(1u, o.done) << fileops::errorText(o.error);
    EXPECT_EQ("a photo", read(home + "/DCIM/a.jpg"));
    EXPECT_EQ("another", read(home + "/DCIM/sub/b.jpg"));
    EXPECT_FALSE(fs::exists(on_disk + "/DCIM"));
}

TEST_F(Phones, APhotoTakenMeanwhileStays) {
    write(on_disk + "/DCIM/a.jpg", "a photo");
    write(on_disk + "/DCIM/b.jpg", "another");
    fileops::Hooks hooks;
    hooks.progress = [&](const fileops::Progress& p) { if (p.bytes >= 14) write(on_disk + "/DCIM/c.jpg", "just taken"); };
    const auto o = mediaops::copy(*areas, {phone + "/Storage/DCIM"}, home, hooks, true);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ(ENOTEMPTY, o.error);
    EXPECT_EQ("just taken", read(on_disk + "/DCIM/c.jpg"));
    EXPECT_EQ("a photo", read(home + "/DCIM/a.jpg"));
}

TEST_F(Phones, AFileThatChangedMeanwhileStays) {
    write(on_disk + "/note.txt", "first");
    fileops::Hooks hooks;
    hooks.progress = [&](const fileops::Progress& p) { if (p.bytes >= 5) write(on_disk + "/note.txt", "first and more"); };
    const auto o = mediaops::copy(*areas, {phone + "/Storage/note.txt"}, home, hooks, true);
    EXPECT_EQ(1u, o.failed);
    EXPECT_EQ("first and more", read(on_disk + "/note.txt"));
}

TEST_F(Phones, SkippedItStaysThere) {
    write(on_disk + "/a.jpg", "a photo");
    write(home + "/a.jpg", "mine");
    fileops::Hooks skip;
    skip.ask = [](const std::string&, bool) { return Choice::Skip; };
    const auto o = mediaops::copy(*areas, {phone + "/Storage/a.jpg"}, home, skip, true);
    EXPECT_EQ(1u, o.skipped);
    EXPECT_EQ("a photo", read(on_disk + "/a.jpg"));
    EXPECT_EQ("mine", read(home + "/a.jpg"));
}

TEST_F(Phones, WhatWasChangedHereIsKeptWhenItsOpenedAgain) {
    write(on_disk + "/note.txt", "from the phone");
    std::string local, kept;
    ASSERT_EQ(0, mediaops::fetch(phone + "/Storage/note.txt", local, kept));
    EXPECT_EQ("from the phone", read(local));
    ASSERT_EQ(0, mediaops::fetch(phone + "/Storage/note.txt", local, kept));
    EXPECT_EQ("", kept) << "nothing was changed";
    write(local, "changed here");
    write(home + "/Downloads/note.txt", "something else");
    ASSERT_EQ(0, mediaops::fetch(phone + "/Storage/note.txt", local, kept));
    EXPECT_EQ("from the phone", read(local));
    EXPECT_EQ(home + "/Downloads/note (2).txt", kept);
    EXPECT_EQ("changed here", read(kept));
    EXPECT_EQ("something else", read(home + "/Downloads/note.txt"));
}

}  // namespace
