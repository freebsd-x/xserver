// Opening and making archives (archive_ops.h), with the real xarchive ($XARCHIVE), in
// folders made for it. Also ones made to do harm.
#include "xserver/archive_ops.h"
#include <gtest/gtest.h>
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx::xserver;
using namespace fbx::xserver::archiveops;
using fileops::Areas;
using fileops::Choice;
using fileops::Hooks;
using fileops::Outcome;
namespace fs = std::filesystem;

namespace {

struct In { std::string name, data; unsigned type = AE_IFREG; std::string link = {}; unsigned mode = 0644; };

// Old ("traditional") zip encryption checks a password by one byte of its 12-byte
// header, so 1 wrong password in 256 passes that check and is found out only by
// the garbled data after it. This finds such a password for a zip's first entry.
std::string aWrongPasswordThatLooksRight(const std::string& zip, const std::string& right) {
    std::ifstream f(zip, std::ios::binary);
    std::string z((std::istreambuf_iterator<char>(f)), {});
    const auto u8 = [&](size_t i) { return static_cast<uint8_t>(z.at(i)); };
    const auto u16 = [&](size_t i) { return static_cast<uint32_t>(u8(i) | u8(i + 1) << 8); };
    const uint32_t flags = u16(6), time = u16(10), crc = u16(14) | u16(16) << 16;
    const size_t header = 30 + u16(26) + u16(28);
    // (With the length after the data, as libarchive writes it, the check is the time's high byte.)
    const uint8_t check = (flags & 8) ? static_cast<uint8_t>(time >> 8) : static_cast<uint8_t>(crc >> 24);
    const auto crcByte = [](uint32_t c, uint8_t b) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        return c;
    };
    for (int n = 0; n < 1000000; ++n) {
        const std::string p = "wrong-" + std::to_string(n);
        if (p == right) continue;
        uint32_t k0 = 0x12345678, k1 = 0x23456789, k2 = 0x34567890;
        const auto update = [&](uint8_t c) {
            k0 = crcByte(k0, c);
            k1 = (k1 + (k0 & 0xFF)) * 134775813u + 1;
            k2 = crcByte(k2, static_cast<uint8_t>(k1 >> 24));
        };
        for (char c : p) update(static_cast<uint8_t>(c));
        uint8_t last = 0;
        for (size_t i = 0; i < 12; ++i) {
            const uint16_t t = static_cast<uint16_t>(k2 | 2);
            last = static_cast<uint8_t>(u8(header + i) ^ static_cast<uint8_t>((t * (t ^ 1)) >> 8));
            update(last);
        }
        if (last == check) return p;
    }
    return {};
}

class ArchiveOps : public ::testing::Test {
protected:
    std::string home, outside;
    std::optional<Areas> areas;
    Hooks quiet;

    static std::string made(std::string p) { EXPECT_TRUE(::mkdtemp(p.data())); return fs::canonical(p).string(); }
    void SetUp() override {
        const char* r = std::getenv("XARCHIVE");
        ASSERT_TRUE(r && *r) << "XARCHIVE names the reader";
        setReader(r);
        home = made("/tmp/fbx-archive-home-XXXXXX");
        outside = made("/tmp/fbx-archive-outside-XXXXXX");
        areas.emplace(home, std::vector<fileops::Area>{});
        write(outside + "/secret", "secret");
        fs::create_directories(home + "/to");
    }
    void TearDown() override {
        EXPECT_EQ("secret", read(outside + "/secret"));
        EXPECT_EQ(1, std::distance(fs::directory_iterator(outside), fs::directory_iterator{}));
        for (const auto& e : fs::recursive_directory_iterator(home)) EXPECT_FALSE(e.path().filename().string().starts_with(".fbx-part")) << e.path();
        fs::remove_all(home);
        fs::remove_all(outside);
    }
    static void write(const std::string& p, const std::string& s) { fs::create_directories(fs::path(p).parent_path()); std::ofstream(p) << s; }
    static std::string read(const std::string& p) { std::ifstream in(p); std::stringstream s; s << in.rdbuf(); return s.str(); }
    static std::vector<std::string> in(const std::string& d) {
        std::vector<std::string> v;
        for (const auto& e : fs::directory_iterator(d)) v.push_back(e.path().filename().string());
        std::sort(v.begin(), v.end());
        return v;
    }
    std::string make(const std::string& name, const std::vector<In>& what, const std::string& password = {}) {
        const std::string path = home + "/" + name;
        auto* a = archive_write_new();
        if (name.ends_with(".zip")) archive_write_set_format_zip(a); else archive_write_set_format_pax_restricted(a);
        if (!password.empty()) {
            EXPECT_EQ(ARCHIVE_OK, archive_write_set_options(a, "zip:encryption=traditional")) << archive_error_string(a);
            archive_write_set_passphrase(a, password.c_str());
        }
        EXPECT_EQ(ARCHIVE_OK, archive_write_open_filename(a, path.c_str()));
        for (const auto& w : what) {
            auto* e = archive_entry_new();
            archive_entry_set_pathname(e, w.name.c_str());
            archive_entry_set_mtime(e, 1700000000, 0);
            archive_entry_set_perm(e, w.mode);
            if (w.type) archive_entry_set_filetype(e, w.type);
            if (w.type == AE_IFREG) archive_entry_set_size(e, static_cast<la_int64_t>(w.data.size()));
            if (w.type == AE_IFLNK) archive_entry_set_symlink(e, w.link.c_str());
            if (w.type == 0) { archive_entry_set_filetype(e, AE_IFREG); archive_entry_set_hardlink(e, w.link.c_str()); }
            EXPECT_GE(archive_write_header(a, e), ARCHIVE_WARN) << archive_error_string(a);
            if (w.type == AE_IFREG) archive_write_data(a, w.data.data(), w.data.size());
            archive_entry_free(e);
        }
        archive_write_close(a);
        archive_write_free(a);
        return path;
    }
    Outcome out(const std::string& a, const std::string& password = {}, const std::vector<std::string>& wanted = {}) {
        return unpack(*areas, a, home + "/to", password, wanted, quiet);
    }
};

TEST_F(ArchiveOps, ListsWithTheFoldersItDoesntName) {
    std::vector<Entry> v;
    ASSERT_EQ(0, list(*areas, make("a.zip", {{"top/deep/one.txt", "12345"}, {"two.txt", "2"}}), "", v));
    ASSERT_EQ(4u, v.size());
    EXPECT_EQ("top", v[0].path);
    EXPECT_EQ(fileops::Kind::Folder, v[0].kind);
    EXPECT_EQ("top/deep", v[1].path);
    EXPECT_EQ("top/deep/one.txt", v[2].path);
    EXPECT_EQ(5, v[2].size);
    EXPECT_EQ("two.txt", v[3].path);
}

TEST_F(ArchiveOps, SeveralThingsGetAFolderOneDoesnt) {
    EXPECT_EQ(1u, out(make("many.tar", {{"a", "1"}, {"b/c", "2"}})).done);
    EXPECT_EQ("2", read(home + "/to/many/b/c"));
    EXPECT_EQ(1u, out(make("single.zip", {{"album/x", "3"}, {"album/y", "4"}})).done);
    EXPECT_EQ("4", read(home + "/to/album/y"));
    EXPECT_EQ((std::vector<std::string>{"album", "many"}), in(home + "/to"));
    struct stat st{};
    ASSERT_EQ(0, ::stat((home + "/to/album/x").c_str(), &st));
    EXPECT_EQ(1700000000, st.st_mtim.tv_sec);
}

TEST_F(ArchiveOps, JustTheOnesWanted) {
    const auto a = make("a.tar", {{"d/one", "1"}, {"d/sub/two", "2"}, {"d/subway", "no"}, {"three", "3"}});
    const Outcome o = out(a, "", {"d/sub", "three"});
    EXPECT_EQ(2u, o.done);
    EXPECT_EQ((std::vector<std::string>{"sub", "three"}), in(home + "/to"));
    EXPECT_EQ("2", read(home + "/to/sub/two"));
}

TEST_F(ArchiveOps, AskedAboutWhatsThere) {
    const auto a = make("a.zip", {{"note", "new"}});
    write(home + "/to/note", "old");
    Hooks h;
    Choice c = Choice::Skip;
    h.ask = [&](const std::string& n, bool) { EXPECT_EQ("note", n); return c; };
    EXPECT_EQ(1u, unpack(*areas, a, home + "/to", "", {}, h).skipped);
    EXPECT_EQ("old", read(home + "/to/note"));
    c = Choice::KeepBoth;
    EXPECT_EQ(1u, unpack(*areas, a, home + "/to", "", {}, h).done);
    EXPECT_EQ(2u, in(home + "/to").size());
    EXPECT_EQ("old", read(home + "/to/note"));
    c = Choice::Replace;
    Outcome o = unpack(*areas, a, home + "/to", "", {}, h);
    EXPECT_EQ("new", read(home + "/to/note"));
    // Undone: the old one is out of the Trash again.
    EXPECT_EQ(0u, fileops::undo(*areas, o.changes, quiet).failed);
    EXPECT_EQ("old", read(home + "/to/note"));
}

TEST_F(ArchiveOps, Passwords) {
    const auto a = make("a.zip", {{"s", "hidden words"}}, "open sesame");
    EXPECT_EQ(ENEEDAUTH, out(a).error);
    EXPECT_EQ(EAUTH, out(a, "wrong").error);
    EXPECT_TRUE(in(home + "/to").empty());
    EXPECT_EQ(1u, out(a, "open sesame").done);
    EXPECT_EQ("hidden words", read(home + "/to/s"));
    std::vector<Entry> v;
    ASSERT_EQ(0, list(*areas, a, "", v));
    EXPECT_TRUE(v.at(0).encrypted);
}

TEST_F(ArchiveOps, AWrongPasswordThatPassesTheZipsCheckIsStillWrong) {
    const auto a = make("a.zip", {{"s", std::string(4000, 'h') + "hidden words"}}, "open sesame");
    const std::string looks_right = aWrongPasswordThatLooksRight(a, "open sesame");
    ASSERT_FALSE(looks_right.empty());
    EXPECT_EQ(EAUTH, out(a, looks_right).error) << looks_right;   // not "damaged"
    EXPECT_TRUE(in(home + "/to").empty());
    EXPECT_EQ(1u, out(a, "open sesame").done);
}

TEST_F(ArchiveOps, NothingGetsOut) {
    const std::string away = outside + "/new";
    const auto a = make("evil.tar", {
        {"../up", "x"}, {away, "x"}, {"a/../../up2", "x"}, {"ok", "fine"},
        {"abs", "", AE_IFLNK, outside}, {"abs/through", "x"},
        {"rel", "", AE_IFLNK, "../../../../../.." + outside}, {"rel/secret", "x"},
        {"in", "", AE_IFLNK, "ok"}, {"in/side", "x"},
        {"hard", "", 0, "../../a.tar"}, {"hard2", "", 0, "in"}});
    const Outcome o = out(a);
    EXPECT_EQ(1u, o.done);
    EXPECT_GE(o.failed, 6u);
    EXPECT_FALSE(fs::exists(home + "/up"));
    EXPECT_FALSE(fs::exists(home + "/up2"));
    EXPECT_FALSE(fs::exists(home + "/to/up2"));
    EXPECT_EQ("fine", read(home + "/to/evil/ok"));
    EXPECT_TRUE(fs::is_symlink(home + "/to/evil/in"));
    EXPECT_FALSE(fs::is_symlink(home + "/to/evil/abs"));
    EXPECT_FALSE(fs::is_symlink(home + "/to/evil/rel"));
}

TEST_F(ArchiveOps, HarmlessLinksStay) {
    EXPECT_EQ(1u, out(make("l.tar", {{"d/file", "x"}, {"d/e/up", "", AE_IFLNK, "../file"}, {"d/twin", "", 0, "d/file"}, {"d/run", "#!", AE_IFREG, "", 04755}})).done);
    EXPECT_EQ("x", read(home + "/to/d/e/up"));
    EXPECT_EQ("x", read(home + "/to/d/twin"));
    struct stat st{};
    ASSERT_EQ(0, ::stat((home + "/to/d/run").c_str(), &st));
    EXPECT_EQ(0755u, st.st_mode & 07777u) << "never as its owner";
}

TEST_F(ArchiveOps, DamagedOrNone) {
    const auto a = make("big.zip", {{"noise", [] { std::string s; unsigned x = 1; for (int i = 0; i < 200000; ++i) { x = x * 1103515245 + 12345; s += static_cast<char>(x >> 16); } return s; }()}});
    fs::resize_file(a, fs::file_size(a) / 2);
    Outcome o = out(a);
    EXPECT_EQ(0u, o.done);
    EXPECT_EQ(EBADMSG, o.error);
    write(home + "/no.zip", "this is only a letter to somebody");
    EXPECT_EQ(EFTYPE, out(home + "/no.zip").error);
    write(home + "/empty.zip", "");
    EXPECT_EQ(EFTYPE, out(home + "/empty.zip").error);
    EXPECT_EQ(ENOENT, out(home + "/gone.zip").error);
    EXPECT_NE(0, out(outside + "/secret").error);
    EXPECT_TRUE(in(home + "/to").empty());
}

TEST_F(ArchiveOps, StoppedLeavesNothing) {
    const auto a = make("a.tar", {{"one", std::string(3000000, 'x')}, {"two", std::string(3000000, 'y')}});
    std::atomic<bool> stop{false};
    Hooks h;
    h.stop = &stop;
    h.progress = [&](const fileops::Progress& p) { EXPECT_LE(p.bytes, p.total); if (p.bytes > 1000000) stop = true; };
    const Outcome o = unpack(*areas, a, home + "/to", "", {}, h);
    EXPECT_TRUE(o.stopped);
    EXPECT_EQ("Stopped. Nothing was extracted.", say(false, o));
    EXPECT_TRUE(in(home + "/to").empty());
}

TEST_F(ArchiveOps, KoreanNames) {
    // 한글.txt, as Windows put it in a zip
    EXPECT_EQ(1u, out(make("k.zip", {{"\xC7\xD1\xB1\xDB.txt", "k"}})).done);
    EXPECT_EQ("k", read(home + "/to/한글.txt"));
}

TEST_F(ArchiveOps, PacksAndUnpacks) {
    write(home + "/src/사진/a.txt", "one");
    write(home + "/src/사진/deep/b.txt", std::string(500000, 'b'));
    fs::create_directories(home + "/src/사진/nothing");
    fs::create_symlink("a.txt", home + "/src/사진/link");
    write(home + "/src/c.txt", "three");
    for (const char* end : {".zip", ".tar", ".tar.gz", ".tar.xz", ".tar.zst", ".tar.bz2", ".tgz"}) {
        const std::string a = home + "/packed" + end;
        const Outcome p = pack(*areas, a, {home + "/src/사진", home + "/src/c.txt"}, quiet);
        ASSERT_EQ(1u, p.done) << end << ": " << say(true, p);
        EXPECT_EQ(0u, p.failed) << end;
        const Outcome o = out(a);
        ASSERT_EQ(1u, o.done) << end << ": " << say(false, o);
        EXPECT_EQ(0u, o.failed) << end << ": " << say(false, o);
        EXPECT_EQ("one", read(home + "/to/packed/사진/link")) << end;
        EXPECT_EQ(500000u, fs::file_size(home + "/to/packed/사진/deep/b.txt")) << end;
        EXPECT_TRUE(fs::is_directory(home + "/to/packed/사진/nothing")) << end;
        EXPECT_EQ("three", read(home + "/to/packed/c.txt")) << end;
        fs::remove_all(home + "/to/packed");
    }
}

TEST_F(ArchiveOps, AFileWithHolesIsAsLongAsItWas) {
    // A disk image, as tar packs it: what's empty is only said, at its end too.
    auto* a = archive_write_new();
    archive_write_set_format_pax_restricted(a);
    ASSERT_EQ(ARCHIVE_OK, archive_write_open_filename(a, (home + "/disk.tar").c_str()));
    auto* e = archive_entry_new();
    archive_entry_set_pathname(e, "disk.img");
    archive_entry_set_perm(e, 0644);
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_size(e, 3 << 20);
    archive_entry_sparse_add_entry(e, 0, 4096);
    archive_entry_sparse_add_entry(e, 1 << 20, 4096);
    ASSERT_GE(archive_write_header(a, e), ARCHIVE_WARN) << archive_error_string(a);
    std::string all(3 << 20, '\0');
    all.replace(0, 4096, 4096, 'a');
    all.replace(1 << 20, 4096, 4096, 'b');
    ASSERT_GT(archive_write_data(a, all.data(), all.size()), 0) << archive_error_string(a);
    archive_entry_free(e);
    ASSERT_EQ(ARCHIVE_OK, archive_write_close(a));
    archive_write_free(a);
    ASSERT_LT(fs::file_size(home + "/disk.tar"), 100000u);
    EXPECT_EQ(1u, out(home + "/disk.tar").done);
    const std::string got = read(home + "/to/disk.img");
    EXPECT_EQ(all.size(), got.size());
    EXPECT_TRUE(got == all);
}

TEST_F(ArchiveOps, PackingAFolderIntoItself) {
    write(home + "/src/a", "1");
    EXPECT_EQ(1u, pack(*areas, home + "/src/self.zip", {home + "/src"}, quiet).done);
    std::vector<Entry> v;
    ASSERT_EQ(0, list(*areas, home + "/src/self.zip", "", v));
    EXPECT_EQ(2u, v.size());
    EXPECT_EQ(EINVAL, pack(*areas, home + "/x.doc", {home + "/src"}, quiet).error);
    EXPECT_NE(0, pack(*areas, home + "/x.zip", {outside + "/secret"}, quiet).error);
    EXPECT_FALSE(fs::exists(home + "/x.zip"));
}

TEST(ArchiveNames, Base) {
    EXPECT_EQ("photos", baseOf("photos.tar.gz"));
    EXPECT_EQ("Photos", baseOf("Photos.ZIP"));
    EXPECT_EQ("a.b", baseOf("a.b.7z"));
    EXPECT_EQ("strange files", baseOf("strange"));
    EXPECT_EQ(".zip files", baseOf(".zip"));
}

}  // namespace
