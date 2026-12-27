// What Recovery writes over by itself (recovery_fill.h): only free places, only at the front of
// each piece of the disk, and nothing at all when one number doesn't agree.
#include "xserver/recovery_fill.h"
#include <cstdlib>
#include <fstream>
#include <gtest/gtest.h>
#include <sys/stat.h>

using namespace fbx::xserver::recovery;

namespace {
constexpr uint64_t M = 1 << 20;
const std::string kLabel = "----\nLABEL 0 \n----\n    txg: 703\n    version: 5000\n    state: 1\n    name: 'zroot'\n    pool_guid: 40\n    hostid: 0\n    top_guid: 10\n    guid: 10\n"
    "    vdev_children: 1\n    vdev_tree:\n        type: 'disk'\n        ashift: 12\n        asize: 100663296\n        guid: 10\n        id: 0\n        metaslab_array: 2\n"
    "        metaslab_shift: 25\n    labels = 0 1 2 3 \n";
const std::string kCheck = "\nTraversing all blocks to verify nothing leaked ...\n\n\n\tNo leaks (block sum matches space maps exactly)\n\n\tbp count:   9\n"
    "\tbp allocated:      33566720      avg:  82033     compression:   1.00\n\tbp deduped:             0    ref>1:      0   deduplication:   1.00\n"
    "\tbp cloned:           4096    count:      1\n";
// Pieces of 32 MB: the first with 4 KB used; the second full but for 8 KB, 1 MB into it; the third with 12 KB used, 5 MB into it.
const std::string kMap = "\nMetaslabs:\n\tvdev          0\t  metaslab shift   25   ms_unflushed_phys object 69\n\tmetaslabs     3   offset                spacemap          free        \n"
    "\t---------------   -------------------   ---------------   ------------\n\tmetaslab      0   offset            0   spacemap     31   free     31M\n"
    "ALLOC: 0 4096\nspace map object 31:\n  smp_length = 0x10\n  smp_alloc = 0x1000\n"
    "\tmetaslab      1   offset      2000000   spacemap     32   free       8K\nALLOC: 33554432 1048576\nALLOC: 34611200 32497664\n"
    "\tmetaslab      2   offset      4000000   spacemap     33   free     32M\nALLOC: 72351744 12288\n\n";
// The first piece's own changes, which are in the map; then the log: 4 KB of the first piece given back and 8 KB
// taken, the same again in the third; the second's are older than what its map has (unflushed txg).
const std::string kLog = "\tmetaslab      0   offset            0   spacemap     31   free     31M\nspace map object 31:\n\t    [     1] A range: 000000000000-0000000fffff size: 00100000\n"
    "\nLog Space Maps in Pool:\nLog Spacemap object 44 txg 700\nspace map object 44:\n  smp_length = 0x28\n  smp_alloc = 0x1000\n\t    [     0] ALLOC: txg 700 pass 1\n"
    "\t    [     1] A range: 000000100000-000000101fff size: 00002000 vdev: 0\n\t    [     2] FREE: txg 700 pass 1\n\t    [     3] PADDING\n"
    "\t    [     4] F range: 000000000000-000000000fff size: 00001000 vdev: 0\n\t    [     5] A range: 000002100000-000002101fff size: 00002000 vdev: 0\n"
    "Log Spacemap object 45 txg 701\nspace map object 45:\n\t    [     0] F range: 000004500000-000004500fff size: 00001000 vdev: 0\n\n";
std::string flushed(const char* first = "700", const char* second = "701") {     // kMap with each piece's txg
    std::string m = kMap;
    m.insert(m.find("\tmetaslab      1"), std::string("\tunflushed txg=") + first + "\n");
    m.insert(m.find("\tmetaslab      2"), std::string("\tunflushed txg=") + second + "\n");
    return m + "\tunflushed txg=700\n";
}
constexpr uint64_t kSize = 101 * M;
std::vector<Place> places(const std::string& l = kLabel, const std::string& c = kCheck, const std::string& m = kMap, uint64_t size = kSize) { return passedBy(l, c, m, "", size, "zroot"); }
std::string with(std::string s, const std::string& a, const std::string& b) {
    const size_t i = s.find(a);
    EXPECT_NE(i, std::string::npos) << a;
    return i == std::string::npos ? s : s.replace(i, a.size(), b);
}
}

TEST(RecoveryFill, OnlyWhatIsFreeAtTheFrontOfEachPiece) {
    EXPECT_EQ(places(), (std::vector<Place>{{4 * M + 4096, 8 * M - 4096}, {4 * M + 33 * M, 8192}, {4 * M + 64 * M, 5 * M}, {4 * M + 69 * M + 12288, 3 * M - 12288}}));
}

// zdb's own mistake about the last used place of a piece, and only that one.
TEST(RecoveryFill, APieceUsedToItsEnd) {
    const auto as = [](const char* size) { return places(kLabel, kCheck, with(kMap, "ALLOC: 34611200 32497664", std::string("ALLOC: 34611200 ") + size)); };
    EXPECT_EQ(as("18446744073708494848"), places());            // (32 MB - 34611200, as it says it)
    EXPECT_TRUE(as("18446744073708490752").empty());
    EXPECT_TRUE(as("0").empty());
}

// What zdb's map leaves out: found in the VM on 2026-12-27, where 120 KB in use looked free.
TEST(RecoveryFill, TheLastChangesAreInALogOfTheirOwn) {
    // (4 KB back and 8 KB more in the first piece, 4 KB back in the third: the same sum.)
    const auto with_log = [](const std::string& map, const std::string& log) { return passedBy(kLabel, kCheck, map, log, kSize, "zroot"); };
    const auto p = with_log(flushed(), kLog);
    EXPECT_EQ(p, (std::vector<Place>{{4 * M, M}, {5 * M + 8192, 7 * M - 8192}, {4 * M + 33 * M, 8192}, {4 * M + 64 * M, 5 * M + 4096}, {4 * M + 69 * M + 12288, 3 * M - 12288}}));
    EXPECT_TRUE(with_log(flushed("701"), kLog).empty());        // (some of it was in the map already: the sum says so)
    EXPECT_TRUE(with_log(flushed("700", "700"), kLog).empty());
    const auto log = [&](const char* a, const char* b) { return with_log(flushed(), with(kLog, a, b)).empty(); };
    EXPECT_TRUE(log("A range: 000000100000-000000101fff size: 00002000", "A range: 000000100000-000000100fff size: 00001000"));
    EXPECT_TRUE(log("A range: 000000100000-000000101fff", "A range: 000000000000-000000001fff"));       // (used already)
    EXPECT_TRUE(log("F range: 000000000000-000000000fff", "F range: 000000200000-000000200fff"));       // (free already)
    EXPECT_TRUE(log("F range: 000004500000-000004500fff size: 00001000 vdev: 0", "F range: 000004500000-000004500fff size: 00001000 vdev: 1"));
    EXPECT_TRUE(log("000004500fff", "000004501fff"));
    EXPECT_TRUE(log("F range: 000004500000", "X range: 000004500000"));
    EXPECT_TRUE(log("object 45 txg 701", "object 45 txg 700"));
    EXPECT_TRUE(log("object 45 txg 701", "object 45"));
}

TEST(RecoveryFill, Used) {
    Used u;
    EXPECT_TRUE(u.add(0, 10)); EXPECT_TRUE(u.add(20, 10)); EXPECT_TRUE(u.add(10, 10));
    EXPECT_FALSE(u.add(29, 5)); EXPECT_FALSE(u.add(0, 1)); EXPECT_FALSE(u.add(5, 100));
    EXPECT_TRUE(u.remove(5, 20));                               // (out of three)
    EXPECT_EQ(u.sum(), 10u); EXPECT_EQ(u.all(), (std::map<uint64_t, uint64_t>{{0, 5}, {25, 30}}));
    EXPECT_FALSE(u.remove(4, 2)); EXPECT_FALSE(u.remove(30, 1)); EXPECT_FALSE(u.remove(24, 2));
}

TEST(RecoveryFill, NothingUnlessAllOfItAgrees) {
    const auto label = [](const char* a, const char* b) { return places(with(kLabel, a, b)).empty(); };
    EXPECT_TRUE(label("'zroot'", "'zroot2'"));
    EXPECT_TRUE(label("state: 1", "state: 0"));                 // (open, or not let go of)
    EXPECT_TRUE(label("vdev_children: 1", "vdev_children: 2"));
    EXPECT_TRUE(label("'disk'", "'mirror'"));
    EXPECT_TRUE(label(" id: 0", " id: 1"));
    EXPECT_TRUE(label("metaslab_shift: 25", "metaslab_shift: 26"));
    EXPECT_TRUE(label("asize: 100663296", "asize: 134217728"));
    EXPECT_TRUE(label("0 1 2 3", "0 1"));                      // (two labels that differ)
    EXPECT_TRUE(places(kLabel + kLabel).empty());
    EXPECT_TRUE(places("").empty());
    const auto check = [](const char* a, const char* b) { return places(kLabel, with(kCheck, a, b)).empty(); };
    EXPECT_TRUE(check("No leaks", "Leaks"));
    EXPECT_TRUE(check("33566720", "33570816"));
    EXPECT_TRUE(check("cloned:           4096", "cloned:              0"));
    EXPECT_TRUE(check("bp deduped:", "bp other:"));
    EXPECT_TRUE(places(kLabel, kCheck + "leaked space: vdev 0, offset 0x0, size 4096\n").empty());
    EXPECT_TRUE(places(kLabel, "").empty());
    const auto map = [](const char* a, const char* b) { return places(kLabel, kCheck, with(kMap, a, b)).empty(); };
    EXPECT_TRUE(map("ALLOC: 0 4096\n", ""));                    // (used, and not said)
    EXPECT_TRUE(map("ALLOC: 0 4096\n", "ALLOC: 0 4095\n"));
    EXPECT_TRUE(map("ALLOC: 0 4096\n", "ALLOC: 0\n"));
    EXPECT_TRUE(map("ALLOC: 0 4096\n", "ALLOC: 4096 0\n"));
    EXPECT_TRUE(map("ALLOC: 72351744 12288", "ALLOC: 72351744 99999744"));
    EXPECT_TRUE(map("ALLOC: 34611200 32497664", "ALLOC: 33554432 32497664"));    // (one over another)
    EXPECT_TRUE(map("2000000   spacemap", "3000000   spacemap"));
    EXPECT_TRUE(map("metaslab      1 ", "metaslab      2 "));
    EXPECT_TRUE(map("metaslabs     3", "metaslabs     4"));
    EXPECT_TRUE(map("shift   25", "shift   24"));
    EXPECT_TRUE(places(kLabel, kCheck, kMap + kMap).empty());
    EXPECT_TRUE(places(kLabel, kCheck, kMap.substr(0, kMap.find("\tmetaslab      2"))).empty());         // (cut short)
    EXPECT_TRUE(places(kLabel, kCheck, "").empty());
    EXPECT_TRUE(places(kLabel, kCheck, kMap, 99 * M).empty());                 // (a smaller partition than the pool's)
    EXPECT_FALSE(fill("/nowhere/at/all", {{0, 1}}, {}));
    EXPECT_FALSE(fill("/dev/null", {}, {}));
}

// A pool made here, in a file, by what makes FreeBSD's own images: text in every free place at the
// front of its pieces is gone after, and every block of its files is still right.
TEST(RecoveryFill, ARealPool) {
    if (::access("/usr/sbin/makefs", X_OK) != 0 || ::access("/usr/sbin/zdb", X_OK) != 0) GTEST_SKIP() << "no makefs or zdb";
    // (Not "zroot": zdb takes no pool whose name this computer's own has.)
    char dir[] = "/tmp/fbx-fill-XXXXXX";
    ASSERT_NE(::mkdtemp(dir), nullptr);
    const std::string d = dir, disk = d + "/dev/pool.img";
    const auto sh = [](const std::string& c) {
        std::string out;
        FILE* p = ::popen((c + " 2>&1").c_str(), "r");
        char b[4096];
        for (size_t n; p && (n = std::fread(b, 1, sizeof(b), p)) > 0;) out.append(b, n);
        return p && ::pclose(p) == 0 ? out : std::string();
    };
    struct Gone { std::string d; ~Gone() { (void)!std::system(("rm -rf '" + d + "'").c_str()); } } gone{d};
    (void)sh("mkdir " + d + "/dev " + d + "/tree && dd if=/dev/random of=" + d + "/tree/a bs=1m count=70 && dd if=/dev/random of=" + d + "/tree/b bs=64k count=9");
    (void)sh("makefs -t zfs -s 512m -o poolname=fbxtry -o rootpath=/ -o fs=fbxtry " + disk + " " + d + "/tree");
    struct stat st{};
    ASSERT_EQ(::stat(disk.c_str(), &st), 0);
    const auto check = [&](const char* how) { return sh("/usr/sbin/zdb -e -p " + d + "/dev " + how + " fbxtry"); };
    const std::string label = sh("/usr/sbin/zdb -l " + disk), map = check("-m --allocated-map"), log = sh("/usr/sbin/zdb -e -p " + d + "/dev -mmmm fbxtry 0 0");
    const auto p = passedBy(label, check("-b"), map, log, static_cast<uint64_t>(st.st_size), "fbxtry");
    ASSERT_GT(p.size(), 2u) << label << map;
    const std::string text = "FBXKNOWNTEXT";
    std::fstream f(disk, std::ios::in | std::ios::out | std::ios::binary);
    for (const auto& a : p) { f.seekp(static_cast<std::streamoff>(a.at)); f << text; f.seekp(static_cast<std::streamoff>(a.at + a.size - text.size())); f << text; }
    f.close();
    int last = 0;
    ASSERT_TRUE(fill(disk, p, [&](int n) { EXPECT_GT(n, last); last = n; }));
    EXPECT_EQ(last, 100);
    std::ifstream in(disk, std::ios::binary);
    for (const auto& a : p) {
        std::string got(a.size, 'x');
        in.seekg(static_cast<std::streamoff>(a.at));
        in.read(got.data(), static_cast<std::streamsize>(got.size()));
        EXPECT_EQ(got.find_first_not_of('\0'), std::string::npos) << a.at;
    }
    const std::string after = check("-bcc");                    // (every block read, and its checksum)
    EXPECT_NE(after.find("No leaks"), std::string::npos) << after;
    EXPECT_EQ(after.find("Error counts"), std::string::npos) << after;
}
