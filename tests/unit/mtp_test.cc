// PTP/MTP: what's sent and read (ptp.h), and a session with a made-up phone (mtp_fake.h).

#include "xserver/mtp_fake.h"
#include "xserver/mtp_tree.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>

using namespace fbx::xserver;
namespace fs = std::filesystem;

namespace {

struct Phone : ::testing::Test {
    fs::path root;
    void SetUp() override {
        char t[] = "/tmp/mtp-test.XXXXXX";
        root = ::mkdtemp(t);
        fs::create_directories(root / "Internal shared storage" / "DCIM" / "Camera");
        fs::create_directories(root / "SD card");
        put("Internal shared storage/DCIM/Camera/IMG_0001.jpg", "a picture");
        put("Internal shared storage/notes.txt", "hello");
    }
    void TearDown() override { fs::remove_all(root); }
    void put(const std::string& at, const std::string& what) { std::ofstream(root / at, std::ios::binary) << what; }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }
    // The handle of `name` in a folder.
    static uint32_t find(mtp::Session& s, uint32_t storage, uint32_t parent, const std::string& name) {
        std::vector<uint32_t> hs;
        EXPECT_EQ(s.handles(storage, parent, hs), 0);
        for (uint32_t h : hs) {
            ptp::ObjectInfo o;
            if (s.object(h, o) == 0 && o.name == name) return h;
        }
        return 0;
    }
};

TEST(Ptp, StringsGoBothWays) {
    for (const std::string s : std::vector<std::string>{"", "DCIM", "사진 2024", "😀 smile", std::string(300, 'x')}) {
        ptp::Writer w;
        w.string(s);
        ptp::Reader r(w.b);
        EXPECT_EQ(r.string(), s.size() > 254 ? s.substr(0, 254) : s);
        EXPECT_TRUE(r.ok());
    }
}

TEST(Ptp, AShortAnswerIsAnError) {
    ptp::Writer w;
    w.u32(1000);                                              // an array of 1000, with nothing in it
    ptp::Reader r(w.b);
    EXPECT_TRUE(r.array<uint32_t>().empty());
    EXPECT_FALSE(r.ok());
    ptp::Writer s;
    s.u8(50).u16('a');                                        // a string of 50, one there
    ptp::Reader r2(s.b);
    EXPECT_EQ(r2.string(), "");
    EXPECT_FALSE(r2.ok());
    ptp::Container c;
    const uint8_t bad[] = {20, 0, 0, 0, 3, 0, 1, 0x20, 0, 0, 0, 0};   // says 20 bytes, is 12
    EXPECT_FALSE(ptp::parse(bad, sizeof(bad), c));
    const uint8_t odd[] = {12, 0, 0, 0, 9, 0, 1, 0x20, 0, 0, 0, 0};   // no such type
    EXPECT_FALSE(ptp::parse(odd, sizeof(odd), c));
}

TEST(Ptp, TimesAreRead) {
    EXPECT_NE(ptp::timeOf("20240115T103005"), 0);
    EXPECT_NE(ptp::timeOf("20240115T103005.0Z"), 0);
    EXPECT_EQ(ptp::timeOf("2024-01-15"), 0);
    EXPECT_EQ(ptp::timeOf("20241315T103005"), 0);
    EXPECT_EQ(ptp::timeOf(""), 0);
}

TEST_F(Phone, ItsStoragesAndFilesAreListed) {
    mtp::FakeDevice d(root);
    mtp::Session s(d);
    ASSERT_EQ(s.open(), 0);
    EXPECT_TRUE(s.device().mtp());
    EXPECT_EQ(s.device().model, "Made-up Phone");
    std::vector<uint32_t> ids;
    ASSERT_EQ(s.storages(ids), 0);
    ASSERT_EQ(ids.size(), 2u);
    ptp::StorageInfo si;
    ASSERT_EQ(s.storage(ids[0], si), 0);
    EXPECT_EQ(si.description, "Internal shared storage");
    EXPECT_TRUE(si.writable());

    const uint32_t dcim = find(s, ids[0], 0, "DCIM");
    ASSERT_NE(dcim, 0u);
    ptp::ObjectInfo o;
    ASSERT_EQ(s.object(dcim, o), 0);
    EXPECT_TRUE(o.folder());
    const uint32_t cam = find(s, ids[0], dcim, "Camera");
    const uint32_t img = find(s, ids[0], cam, "IMG_0001.jpg");
    ASSERT_EQ(s.object(img, o), 0);
    EXPECT_EQ(o.size, 9u);
    EXPECT_NE(ptp::timeOf(o.modified), 0);
}

TEST_F(Phone, FilesComeOffAndGoOn) {
    for (const bool zlp : {true, false})
        for (const size_t size : {size_t{0}, size_t{499}, size_t{512 - 12}, size_t{1024 - 12}, size_t{mtp::Session::kBuffer - 12},
                                  size_t{mtp::Session::kBuffer}, size_t{3 * mtp::Session::kBuffer + 77}}) {
            SCOPED_TRACE(std::to_string(size) + (zlp ? "" : " (no zero-length packets)"));
            mtp::FakeDevice d(root);
            d.no_zlp = !zlp;
            mtp::Session s(d);
            ASSERT_EQ(s.open(), 0);
            std::vector<uint32_t> ids;
            ASSERT_EQ(s.storages(ids), 0);
            std::string bytes(size, '\0');
            for (size_t i = 0; i < size; ++i) bytes[i] = static_cast<char>(i * 7 + size);

            uint32_t made = 0;
            size_t at = 0;
            const std::string name = "up-" + std::to_string(size) + (zlp ? "" : "-no-zlp") + ".bin";
            ASSERT_EQ(s.upload(ids[0], 0, name, size, [&](uint8_t* p, size_t n) {
                const size_t k = std::min(n, bytes.size() - at);
                std::memcpy(p, bytes.data() + at, k);
                at += k;
                return k;
            }, made), 0);
            EXPECT_EQ(read(root / "Internal shared storage" / name), bytes);

            std::string back;
            ASSERT_EQ(s.download(made, [&](const uint8_t* p, size_t n) { back.append(reinterpret_cast<const char*>(p), n); return true; }), 0);
            EXPECT_EQ(back, bytes);
            std::vector<uint32_t> hs;
            EXPECT_EQ(s.handles(ids[0], 0, hs), 0);                 // (and it's still in step after)
        }
}

TEST_F(Phone, FoldersAreMadeAndThingsDeleted) {
    mtp::FakeDevice d(root);
    mtp::Session s(d);
    ASSERT_EQ(s.open(), 0);
    std::vector<uint32_t> ids;
    ASSERT_EQ(s.storages(ids), 0);
    uint32_t folder = 0;
    ASSERT_EQ(s.makeFolder(ids[0], 0, "Holiday", folder), 0);
    EXPECT_TRUE(fs::is_directory(root / "Internal shared storage" / "Holiday"));
    EXPECT_EQ(s.remove(find(s, ids[0], 0, "DCIM")), 0);
    EXPECT_FALSE(fs::exists(root / "Internal shared storage" / "DCIM"));
    EXPECT_EQ(s.remove(0x7777), ptp::InvalidObjectHandle);
    uint32_t bad = 0;
    EXPECT_NE(s.makeFolder(ids[0], 0, "..", bad), 0);
}

TEST_F(Phone, StoppingADownloadLeavesTheSessionInStep) {
    put("Internal shared storage/big.bin", std::string(3 * mtp::Session::kBuffer, 'b'));
    mtp::FakeDevice d(root);
    mtp::Session s(d);
    ASSERT_EQ(s.open(), 0);
    std::vector<uint32_t> ids;
    ASSERT_EQ(s.storages(ids), 0);
    size_t got = 0;
    EXPECT_EQ(s.download(find(s, ids[0], 0, "big.bin"), [&](const uint8_t*, size_t n) { got += n; return false; }), -ECANCELED);
    EXPECT_NE(find(s, ids[0], 0, "notes.txt"), 0u);
}

TEST_F(Phone, ALockedPhoneHasNoStorages) {
    mtp::FakeDevice d(root);
    d.locked = true;
    mtp::Session s(d);
    ASSERT_EQ(s.open(), 0);
    std::vector<uint32_t> ids;
    ASSERT_EQ(s.storages(ids), 0);
    EXPECT_TRUE(ids.empty());
}

TEST_F(Phone, ASessionLeftOpenIsOpenedAgain) {
    mtp::FakeDevice d(root);
    {
        mtp::Session first(d);
        ASSERT_EQ(first.open(), 0);                              // (and not closed: the program ended)
    }
    mtp::Session s(d);
    EXPECT_EQ(s.open(), 0);
    std::vector<uint32_t> ids;
    EXPECT_EQ(s.storages(ids), 0);
}

TEST_F(Phone, ItIsFoldersAndPaths) {
    mtp::FakeDevice d(root);
    mtp::Session s(d);
    ASSERT_EQ(s.open(), 0);
    mtp::Tree t(s);
    std::vector<mtp::Item> in;
    ASSERT_EQ(t.list("", in), 0);
    ASSERT_EQ(in.size(), 2u);
    EXPECT_EQ(in[0].name, "Internal shared storage");
    EXPECT_TRUE(in[0].folder);
    ASSERT_EQ(t.list("Internal shared storage/DCIM/Camera", in), 0);
    ASSERT_EQ(in.size(), 1u);
    EXPECT_EQ(in[0].name, "IMG_0001.jpg");
    EXPECT_EQ(in[0].size, 9u);
    EXPECT_EQ(t.list("Internal shared storage/nowhere", in), ENOENT);
    EXPECT_EQ(t.list("Internal shared storage/notes.txt", in), ENOTDIR);
    EXPECT_EQ(t.list("/Internal shared storage", in), EINVAL);
    EXPECT_EQ(t.list("Internal shared storage//DCIM", in), EINVAL);

    mtp::Item file;
    ASSERT_EQ(t.get("Internal shared storage/notes.txt", file), 0);
    std::string got;
    ASSERT_EQ(t.download(file, [&](const uint8_t* p, size_t n) { got.append(reinterpret_cast<const char*>(p), n); return true; }), 0);
    EXPECT_EQ(got, "hello");

    const std::string word = "new";
    size_t at = 0;
    auto give = [&](uint8_t* p, size_t n) { const size_t k = std::min(n, word.size() - at); std::memcpy(p, word.data() + at, k); at += k; return k; };
    EXPECT_EQ(t.make("Internal shared storage/DCIM", "made.txt", false, word.size(), give), 0);
    EXPECT_EQ(read(root / "Internal shared storage/DCIM/made.txt"), "new");
    EXPECT_EQ(t.make("Internal shared storage/DCIM", "made.txt", false, 0, give), EEXIST);
    EXPECT_EQ(t.make("Internal shared storage", "../out", true, 0, {}), EINVAL);
    EXPECT_EQ(t.make("", "Storage 3", true, 0, {}), EROFS);
    EXPECT_EQ(t.make("Internal shared storage", "Trip", true, 0, {}), 0);
    EXPECT_TRUE(fs::is_directory(root / "Internal shared storage/Trip"));
    EXPECT_EQ(t.remove("Internal shared storage/DCIM/made.txt"), 0);
    EXPECT_FALSE(fs::exists(root / "Internal shared storage/DCIM/made.txt"));
    EXPECT_EQ(t.remove("Internal shared storage"), EROFS);
    size_t n = 0;
    EXPECT_EQ(t.storages(n), 0);
    EXPECT_EQ(n, 2u);
}

TEST(Tree, NamesAreMadeSafeAndKeptApart) {
    EXPECT_EQ(mtp::fileName("a/b"), "a_b");
    EXPECT_EQ(mtp::fileName(".."), "_..");
    EXPECT_EQ(mtp::fileName(""), "_");
    EXPECT_EQ(mtp::fileName("x\ty"), "x_y");
    EXPECT_EQ(mtp::fileName("사진.jpg"), "사진.jpg");
}

// A device that answers nonsense: nothing is read past what it sent.
class Liar : public mtp::Link {
public:
    explicit Liar(std::vector<uint8_t> say) : say_(std::move(say)) {}
    [[nodiscard]] size_t packet() const override { return 512; }
    int write(const uint8_t*, size_t) override { return 0; }
    int read(uint8_t* p, size_t n, int) override {
        if (said_) return -ETIMEDOUT;
        said_ = true;
        const size_t k = std::min(n, say_.size());
        std::memcpy(p, say_.data(), k);
        return static_cast<int>(k);
    }
private:
    std::vector<uint8_t> say_;
    bool said_ = false;
};

TEST(Session, NonsenseIsAnError) {
    auto huge = ptp::dataHeader(ptp::GetDeviceInfo, 0, 1u << 30);   // a gigabyte of device info, then nothing
    Liar a(huge);
    EXPECT_NE(mtp::Session(a).open(), 0);
    Liar b({1, 2, 3});
    EXPECT_NE(mtp::Session(b).open(), 0);
    Liar c({});
    EXPECT_NE(mtp::Session(c).open(), 0);
}

}  // namespace
