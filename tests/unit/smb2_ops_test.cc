// SMB's requests for a shared folder: each field where MS-SMB2 puts it, and answers read as a
// server writes them (and refused when they point outside themselves).
#include "xserver/smb/smb2_ops.h"

#include <gtest/gtest.h>
#include <random>

using namespace fbx::xserver::smb;
using namespace fbx::xserver::smb::wire;

namespace {
// A server's answer: header (with `status`) then `body`.
Bytes answer(uint16_t command, const Bytes& body, uint32_t status = kStatusOk, uint32_t tree = 0, uint64_t session = 0) {
    Header h;
    h.command = command;
    h.flags = kFlagResponse;
    h.status = status;
    h.tree = tree;
    h.session = session;
    return request(h, body);
}
Bytes errorAnswer(uint16_t command, uint32_t status) {
    Bytes b;
    put16(b, 9);
    b.resize(9, 0);
    return answer(command, b, status);
}
uint64_t filetime(int64_t unix_seconds) { return static_cast<uint64_t>(unix_seconds) * 10000000ull + 116444736000000000ull; }
}  // namespace

TEST(SmbOps, Names) {
    EXPECT_EQ(utf16le("a/b"), Bytes({'a', 0, '\\', 0, 'b', 0}));
    const Bytes k = utf16le("문서😀");
    EXPECT_EQ(k.size(), 8u);                        // two letters and a surrogate pair
    EXPECT_EQ(utf8(k.data(), k.size()), "문서😀");
    EXPECT_EQ(utf8(Bytes({0x00, 0xD8, 'a', 0}).data(), 4), "\xEF\xBF\xBD" "a");   // a lone half
    EXPECT_EQ(unixTime(filetime(1767052800)), 1767052800);
    EXPECT_EQ(unixTime(0), 0);
}

TEST(SmbOps, Errors) {
    EXPECT_EQ(errnoOf(kStatusNotFound), ENOENT);
    EXPECT_EQ(errnoOf(kStatusCollision), EEXIST);
    EXPECT_EQ(errnoOf(kStatusDiskFull), ENOSPC);
    EXPECT_EQ(errnoOf(kStatusLogonFailure), EPERM);
    EXPECT_EQ(errnoOf(kStatusSessionDeleted), ENOTCONN);
    EXPECT_EQ(errnoOf(0xC0001234), EIO);
    const Bytes e = errorAnswer(kCreate, kStatusNotFound);
    EXPECT_EQ(statusOf(e.data(), e.size())->error(), ENOENT);
    EXPECT_FALSE(createAnswer(e.data(), e.size()));
}

TEST(SmbOps, SigningIn) {
    const Bytes token = {1, 2, 3};
    const Bytes r = sessionSetup(token);
    EXPECT_EQ(get16(&r[0]), 25);
    EXPECT_EQ(get16(&r[12]), kHeader + 24);
    EXPECT_EQ(get16(&r[14]), 3);
    EXPECT_EQ(Bytes(r.begin() + 24, r.end()), token);
    Bytes body;
    put16(body, 9); put16(body, kSessionEncrypt); put16(body, kHeader + 8); put16(body, 2);
    body.insert(body.end(), {7, 8});
    const Bytes a = answer(kSessionSetup, body, kStatusMoreProcessing, 0, 0x1234);
    const auto s = sessionSetupAnswer(a.data(), a.size());
    ASSERT_TRUE(s);
    EXPECT_EQ(s->status, kStatusMoreProcessing);
    EXPECT_EQ(s->session, 0x1234u);
    EXPECT_EQ(s->flags, kSessionEncrypt);
    EXPECT_EQ(s->token, Bytes({7, 8}));
    Bytes far = a;
    set16(far, kHeader + 6, 500);
    EXPECT_FALSE(sessionSetupAnswer(far.data(), far.size()));
    const Bytes refused = errorAnswer(kSessionSetup, kStatusLogonFailure);
    EXPECT_FALSE(sessionSetupAnswer(refused.data(), refused.size()));
    EXPECT_EQ(statusOf(refused.data(), refused.size())->error(), EPERM);
}

TEST(SmbOps, AShare) {
    const Bytes r = treeConnect("\\\\nas\\사진");
    EXPECT_EQ(get16(&r[0]), 9);
    EXPECT_EQ(get16(&r[4]), kHeader + 8);
    EXPECT_EQ(utf8(&r[8], get16(&r[6])), "\\\\nas\\사진");
    Bytes body;
    put16(body, 16); body.push_back(kShareDisk); body.push_back(0);
    put32(body, kShareEncrypt); put32(body, 0); put32(body, 0x1f01ff);
    const Bytes a = answer(kTreeConnect, body, kStatusOk, 5);
    const auto t = treeConnectAnswer(a.data(), a.size());
    ASSERT_TRUE(t);
    EXPECT_EQ(t->id, 5u);
    EXPECT_EQ(t->type, kShareDisk);
    EXPECT_TRUE(t->flags & kShareEncrypt);
}

TEST(SmbOps, OpeningAndMaking) {
    Open o;
    o.path = "사진/2026/바다.jpg";
    o.disposition = kCreateNew;
    o.access = kGenericWrite | kSynchronize;
    o.options = kNonDirectoryFile;
    const Bytes r = create(o);
    EXPECT_EQ(get16(&r[0]), 57);
    EXPECT_EQ(get32(&r[4]), 2u);                   // impersonation
    EXPECT_EQ(get32(&r[24]), kGenericWrite | kSynchronize);
    EXPECT_EQ(get32(&r[32]), 7u);                  // shared every way
    EXPECT_EQ(get32(&r[36]), kCreateNew);
    EXPECT_EQ(get32(&r[40]), kNonDirectoryFile);
    EXPECT_EQ(get16(&r[44]), kHeader + 56);
    EXPECT_EQ(utf8(&r[56], get16(&r[46])), "사진\\2026\\바다.jpg");
    const Bytes top = create(Open{});
    EXPECT_EQ(get16(&top[46]), 0);                 // the share's top: no name,
    EXPECT_EQ(top.size(), 57u);                    // but a byte of buffer
    Bytes body;
    put16(body, 89); body.push_back(0); body.push_back(0); put32(body, 2);
    put64(body, filetime(1000)); put64(body, filetime(2000)); put64(body, filetime(3000)); put64(body, filetime(4000));
    put64(body, 8192); put64(body, 5000); put32(body, kAttrNormal); put32(body, 0);
    put64(body, 0x11); put64(body, 0x22); put32(body, 0); put32(body, 0);
    const Bytes a = answer(kCreate, body);
    const auto c = createAnswer(a.data(), a.size());
    ASSERT_TRUE(c);
    EXPECT_EQ(c->id.persistent, 0x11u);
    EXPECT_EQ(c->id.volatile_, 0x22u);
    EXPECT_EQ(c->info.size, 5000u);
    EXPECT_EQ(c->info.written, 3000);
    EXPECT_FALSE(c->info.folder());
    EXPECT_FALSE(createAnswer(a.data(), a.size() - 10));
}

TEST(SmbOps, ReadingAndWriting) {
    const FileId f{1, 2};
    const Bytes r = readRequest(f, 1 << 20, 65536);
    EXPECT_EQ(get16(&r[0]), 49);
    EXPECT_EQ(get32(&r[4]), 65536u);
    EXPECT_EQ(get64(&r[8]), 1u << 20);
    EXPECT_EQ(get64(&r[16]), 1u);
    EXPECT_EQ(r.size(), 49u);
    Bytes body;
    put16(body, 17); body.push_back(kHeader + 16); body.push_back(0); put32(body, 4); put32(body, 0); put32(body, 0);
    body.insert(body.end(), {'d', 'a', 't', 'a'});
    const Bytes a = answer(kRead, body);
    EXPECT_EQ(readAnswer(a.data(), a.size()), Bytes({'d', 'a', 't', 'a'}));
    const Bytes end = errorAnswer(kRead, kStatusEndOfFile);
    EXPECT_EQ(readAnswer(end.data(), end.size()), Bytes{});
    Bytes far = a;
    far[kHeader + 4] = 200;
    EXPECT_FALSE(readAnswer(far.data(), far.size()));
    const uint8_t data[3] = {9, 8, 7};
    const Bytes w = writeRequest(f, 10, data, 3);
    EXPECT_EQ(get16(&w[2]), kHeader + 48);
    EXPECT_EQ(get32(&w[4]), 3u);
    EXPECT_EQ(get64(&w[8]), 10u);
    EXPECT_EQ(Bytes(w.begin() + 48, w.end()), Bytes({9, 8, 7}));
    Bytes wb;
    put16(wb, 17); put16(wb, 0); put32(wb, 3); put32(wb, 0); put16(wb, 0); put16(wb, 0);
    const Bytes wa = answer(kWrite, wb);
    EXPECT_EQ(writeAnswer(wa.data(), wa.size()), 3u);
    EXPECT_EQ(closeRequest(f).size(), 24u);
}

namespace {
Bytes entry(std::string_view name, uint64_t size, uint32_t attributes, bool last) {
    const Bytes n = utf16le(name);
    Bytes e;
    const uint32_t whole = static_cast<uint32_t>((64 + n.size() + 7) & ~size_t{7});
    put32(e, last ? 0 : whole); put32(e, 0);
    put64(e, filetime(100)); put64(e, filetime(200)); put64(e, filetime(300)); put64(e, filetime(400));
    put64(e, size); put64(e, (size + 4095) & ~uint64_t{4095}); put32(e, attributes); put32(e, static_cast<uint32_t>(n.size()));
    e.insert(e.end(), n.begin(), n.end());
    if (!last) e.resize(whole, 0);
    return e;
}
}  // namespace

TEST(SmbOps, AFolderListed) {
    const Bytes q = queryDirectory(FileId{3, 4}, true);
    EXPECT_EQ(get16(&q[0]), 33);
    EXPECT_EQ(q[2], kFileDirectoryInformation);
    EXPECT_EQ(q[3], kRestartScans);
    EXPECT_EQ(get16(&q[24]), kHeader + 32);
    EXPECT_EQ(utf8(&q[32], get16(&q[26])), "*");
    Bytes list = entry(".", 0, kAttrDirectory, false);
    for (const Bytes& e : {entry("..", 0, kAttrDirectory, false), entry("여름 사진", 0, kAttrDirectory, false), entry("notes.txt", 1234, kAttrNormal, true)})
        list.insert(list.end(), e.begin(), e.end());
    Bytes body;
    put16(body, 9); put16(body, kHeader + 8); put32(body, static_cast<uint32_t>(list.size()));
    body.insert(body.end(), list.begin(), list.end());
    const Bytes a = answer(kQueryDirectory, body);
    const auto l = queryDirectoryAnswer(a.data(), a.size());
    ASSERT_TRUE(l);
    ASSERT_EQ(l->entries.size(), 2u);
    EXPECT_EQ(l->entries[0].name, "여름 사진");
    EXPECT_TRUE(l->entries[0].info.folder());
    EXPECT_EQ(l->entries[1].name, "notes.txt");
    EXPECT_EQ(l->entries[1].info.size, 1234u);
    EXPECT_EQ(l->entries[1].info.written, 300);
    EXPECT_FALSE(l->done);
    const Bytes none = errorAnswer(kQueryDirectory, kStatusNoMoreFiles);
    EXPECT_TRUE(queryDirectoryAnswer(none.data(), none.size())->done);
    Bytes back = a;
    set32(back, kHeader + 8, 8);                     // next = 8: less than an entry
    EXPECT_FALSE(queryDirectoryAnswer(back.data(), back.size()));
}

TEST(SmbOps, RoomLeft) {
    const Bytes q = queryInfo(FileId{}, kInfoFilesystem, kFsFullSize);
    EXPECT_EQ(get16(&q[0]), 41);
    EXPECT_EQ(q[2], kInfoFilesystem);
    EXPECT_EQ(q[3], kFsFullSize);
    Bytes info;
    put64(info, 1000); put64(info, 250); put64(info, 250); put32(info, 8); put32(info, 512);
    Bytes body;
    put16(body, 9); put16(body, kHeader + 8); put32(body, static_cast<uint32_t>(info.size()));
    body.insert(body.end(), info.begin(), info.end());
    const Bytes a = answer(kQueryInfo, body);
    const auto got = queryInfoAnswer(a.data(), a.size());
    ASSERT_TRUE(got);
    const auto room = fullSize(*got);
    ASSERT_TRUE(room);
    EXPECT_EQ(room->total, 1000u * 4096);
    EXPECT_EQ(room->free, 250u * 4096);
    EXPECT_FALSE(fullSize(Bytes(10)));
}

TEST(SmbOps, RenamingAndDeleting) {
    const Bytes rn = renameTo("새 폴더/a.txt", false);
    EXPECT_EQ(rn[0], 0);
    EXPECT_EQ(get32(&rn[16]), 20u);                  // (ten letters)
    EXPECT_EQ(utf8(&rn[20], 20), "새 폴더\\a.txt");
    const Bytes s = setInfo(FileId{5, 6}, kFileRename, rn);
    EXPECT_EQ(get16(&s[0]), 33);
    EXPECT_EQ(s[2], kInfoFile);
    EXPECT_EQ(s[3], kFileRename);
    EXPECT_EQ(get32(&s[4]), rn.size());
    EXPECT_EQ(get16(&s[8]), kHeader + 32);
    EXPECT_EQ(get64(&s[16]), 5u);
    EXPECT_EQ(Bytes(s.begin() + 32, s.end()), rn);
    EXPECT_EQ(setInfo(FileId{}, kFileDisposition, deleteOnClose()).back(), 1);
}

TEST(SmbOps, RandomAnswers) {
    std::mt19937 rng(11);
    Bytes list = entry("a", 1, 0, false);
    const Bytes last = entry("b", 2, 0, true);
    list.insert(list.end(), last.begin(), last.end());
    Bytes body;
    put16(body, 9); put16(body, kHeader + 8); put32(body, static_cast<uint32_t>(list.size()));
    body.insert(body.end(), list.begin(), list.end());
    const Bytes good = answer(kQueryDirectory, body);
    for (int i = 0; i < 30000; ++i) {
        Bytes b = good;
        for (int j = 0, k = 1 + rng() % 5; j < k; ++j) b[64 + rng() % (b.size() - 64)] = static_cast<uint8_t>(rng());
        if (rng() % 4 == 0) b.resize(64 + rng() % (b.size() - 64));
        (void)queryDirectoryAnswer(b.data(), b.size());
        set16(b, 12, static_cast<uint16_t>(rng() % 0x12));
        (void)createAnswer(b.data(), b.size());
        (void)readAnswer(b.data(), b.size());
        (void)sessionSetupAnswer(b.data(), b.size());
        (void)treeConnectAnswer(b.data(), b.size());
        (void)queryInfoAnswer(b.data(), b.size());
    }
}
