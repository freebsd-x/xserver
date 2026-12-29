// Unit tests for xfetch's web_cache: which of a page's files are kept between visits, for
// how long, and the folder they're in.
#include "../../daemons/xfetch/web_cache.h"
#include "../../daemons/xfetch/site_database.h"
#include "../../daemons/xfetch/site_storage.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;
using namespace fbx::xfetch;

namespace {

constexpr time_t kNow = 1798329600;   // Sun, 27 Dec 2026 00:00:00 GMT
constexpr time_t kDay = 24 * 3600;

Said control(std::string cc) {
    Said s;
    s.content_type = "text/javascript";
    s.cache_control = std::move(cc);
    return s;
}

struct Folder {
    fs::path path;
    Folder() {
        char name[] = "/tmp/webcacheXXXXXX";
        path = fs::path(::mkdtemp(name)) / "web";
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path.parent_path(), ec);
    }
    size_t files() const {
        size_t n = 0;
        for ([[maybe_unused]] const auto& e : fs::directory_iterator(path)) ++n;
        return n;
    }
};

const WebKey kKey{"youtube.com", "https://www.youtube.com/s/base.js", "file"};
KeptFile file(std::string what, time_t until = kNow + kDay) { return {std::move(what), "\"e1\"", "Tue, 22 Dec 2026 08:17:02 GMT", until}; }

}  // namespace

TEST(WebCacheRules, AsLongAsItSays) {
    const Verdict v = judge(control("public, max-age=31536000"), kNow);
    EXPECT_TRUE(v.keep);
    EXPECT_EQ(v.fresh_until, kNow + 365 * kDay);
    EXPECT_EQ(judge(control("Max-Age=60"), kNow).fresh_until, kNow + 60);
    EXPECT_EQ(judge(control("max-age=\"60\""), kNow).fresh_until, kNow + 60);
    EXPECT_EQ(judge(control("max-age=99999999999999999999999"), kNow).fresh_until, kNow + 365 * kDay);
}

TEST(WebCacheRules, TimeSpentOnTheWayCounts) {
    Said s = control("max-age=100");
    s.age = "40";
    EXPECT_EQ(judge(s, kNow).fresh_until, kNow + 60);
    s.age = "100";
    EXPECT_FALSE(judge(s, kNow).keep);   // used up, and nothing to ask with
    s.etag = "\"x\"";
    EXPECT_TRUE(judge(s, kNow).keep);
    EXPECT_EQ(judge(s, kNow).fresh_until, 0);
}

TEST(WebCacheRules, NotWhatIsPrivateOrRefused) {
    for (const char* cc : {"no-store", "private", "private, max-age=600", "max-age=600, No-Store", "max-age=600, private=\"set-cookie, x\""}) {
        Said s = control(cc);
        s.etag = "\"x\"";
        EXPECT_FALSE(judge(s, kNow).keep) << cc;
    }
    Said s = control("public, max-age=600");
    s.set_cookie = true;
    EXPECT_FALSE(judge(s, kNow).keep);
}

TEST(WebCacheRules, NotAPage) {
    Said s = control("public, max-age=600");
    s.content_type = "Text/HTML; charset=utf-8";
    EXPECT_FALSE(judge(s, kNow).keep);
    s.content_type = "application/xhtml+xml";
    EXPECT_FALSE(judge(s, kNow).keep);
    s.content_type = "text/css";
    EXPECT_TRUE(judge(s, kNow).keep);
}

TEST(WebCacheRules, NotWhatDependsOnWhoAsks) {
    Said s = control("max-age=600");
    for (const char* v : {"*", "Cookie", "Accept-Encoding, cookie", "Referer"}) {
        s.vary = v;
        EXPECT_FALSE(judge(s, kNow).keep) << v;
    }
    s.vary = "Accept-Encoding, Origin";
    EXPECT_TRUE(judge(s, kNow).keep);
}

// In the desktop's language, which may be another by the next visit: asked about each time.
TEST(WebCacheRules, ByLanguageIsAskedEachTime) {
    Said s = control("max-age=600");
    s.vary = "Accept-Language";
    EXPECT_FALSE(judge(s, kNow).keep);   // nothing to ask with
    s.etag = "\"a\"";
    EXPECT_TRUE(judge(s, kNow).keep);
}

TEST(WebCacheRules, AskedEachTime) {
    Said s = control("no-cache");
    EXPECT_FALSE(judge(s, kNow).keep);   // nothing to ask with
    s.etag = "\"x\"";
    EXPECT_TRUE(judge(s, kNow).keep);
    EXPECT_EQ(judge(s, kNow).fresh_until, 0);
    s.cache_control = "no-cache, max-age=600";
    EXPECT_EQ(judge(s, kNow).fresh_until, 0);
    s.cache_control = "";
    s.pragma = "no-cache";
    s.expires = "Mon, 28 Dec 2026 00:00:00 GMT";
    EXPECT_EQ(judge(s, kNow).fresh_until, 0);
}

TEST(WebCacheRules, Expires) {
    Said s = control("");
    s.date = "Sun, 27 Dec 2026 00:00:00 GMT";
    s.expires = "Mon, 28 Dec 2026 00:00:00 GMT";
    EXPECT_EQ(judge(s, kNow).fresh_until, kNow + kDay);
    // By the server's clock, not ours.
    EXPECT_EQ(judge(s, kNow + 5000).fresh_until, kNow + 5000 + kDay);
    s.cache_control = "max-age=60";   // said better
    EXPECT_EQ(judge(s, kNow).fresh_until, kNow + 60);
    s.cache_control = "";
    for (const char* past : {"0", "-1", "Sat, 26 Dec 2026 00:00:00 GMT"}) {
        s.expires = past;
        EXPECT_FALSE(judge(s, kNow).keep) << past;
    }
}

TEST(WebCacheRules, GuessedFromHowLongUnchanged) {
    Said s = control("");
    EXPECT_FALSE(judge(s, kNow).keep);   // says nothing at all
    s.last_modified = "Sat, 26 Dec 2026 14:00:00 GMT";   // ten hours ago
    EXPECT_EQ(judge(s, kNow).fresh_until, kNow + 3600);
    s.last_modified = "Fri, 27 Dec 2024 00:00:00 GMT";
    EXPECT_EQ(judge(s, kNow).fresh_until, kNow + kDay);
}

TEST(WebCache, KeptAndFound) {
    Folder f;
    std::string big(3 << 20, 'x');
    big[100000] = '\0';
    big[200000] = '\n';
    {
        WebCache c;
        ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
        EXPECT_FALSE(c.find(kKey));
        c.keep(kKey, file(big));
        c.settle();
    }
    WebCache c;   // the next start
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    const auto got = c.find(kKey);
    ASSERT_TRUE(got);
    EXPECT_TRUE(got->payload == big);
    EXPECT_EQ(got->etag, "\"e1\"");
    EXPECT_EQ(got->last_modified, "Tue, 22 Dec 2026 08:17:02 GMT");
    EXPECT_EQ(got->fresh_until, kNow + kDay);
    struct stat st{};
    ASSERT_EQ(::stat(f.path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0700);
    ASSERT_EQ(::stat(fs::directory_iterator(f.path)->path().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);
}

TEST(WebCache, EachSiteItsOwn) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    c.keep(kKey, file("one"));
    c.settle();
    EXPECT_FALSE(c.find({"other.com", kKey.url, kKey.kind}));
    EXPECT_FALSE(c.find({kKey.site, kKey.url, "script"}));
    EXPECT_FALSE(c.find({kKey.site, kKey.url + "?", kKey.kind}));
    EXPECT_TRUE(c.find(kKey));
}

TEST(WebCache, ReplacedAndFreshened) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    c.keep(kKey, file("one", 0));
    c.freshen(kKey, kNow + 5);
    c.settle();
    EXPECT_EQ(c.find(kKey)->fresh_until, kNow + 5);
    EXPECT_EQ(c.find(kKey)->payload, "one");
    c.keep(kKey, file("", kNow));
    c.settle();
    EXPECT_EQ(c.find(kKey)->payload, "");
    EXPECT_EQ(f.files(), 1u);
    c.freshen({"a", "b", "c"}, 5);   // not there: nothing made
    c.settle();
    EXPECT_EQ(f.files(), 1u);
}

TEST(WebCache, Dropped) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    const WebKey other{kKey.site, "https://www.youtube.com/s/other.js", "file"};
    c.keep(kKey, file("one"));
    c.keep(other, file("two"));
    c.drop(kKey);
    c.drop({"a", "b", "c"});   // not there
    c.settle();
    EXPECT_FALSE(c.find(kKey));
    EXPECT_TRUE(c.find(other));
    EXPECT_EQ(f.files(), 1u);
}

TEST(WebCache, ADamagedOneIsNotUsed) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    c.keep(kKey, file(std::string(100000, 'x')));
    c.settle();
    const fs::path p = fs::directory_iterator(f.path)->path();
    fs::resize_file(p, 90000);
    EXPECT_FALSE(c.find(kKey));
    fs::resize_file(p, 10);
    EXPECT_FALSE(c.find(kKey));
    std::ofstream(p) << "something else\n\n\n\n\n\n\n\n";
    EXPECT_FALSE(c.find(kKey));
}

TEST(WebCache, OddNamesAreNotWritten) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    KeptFile odd = file("x");
    odd.etag = "a\nb";
    c.keep(kKey, odd);
    c.keep({"s", "https://a/\nb", "file"}, file("x"));
    c.settle();
    EXPECT_EQ(f.files(), 0u);
}

TEST(WebCache, TheLongestUnusedGoFirst) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, 10000, 0));
    const auto key = [](int i) { return WebKey{"s", "https://a/" + std::to_string(i), "file"}; };
    for (int i = 0; i < 6; ++i) {
        c.keep(key(i), file(std::string(1500, 'x')));
        c.settle();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(c.find(key(0)));   // used: no longer the first to go
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    c.keep(key(6), file(std::string(1500, 'x')));
    c.settle();
    EXPECT_TRUE(c.find(key(0)));
    EXPECT_FALSE(c.find(key(1)));
    EXPECT_TRUE(c.find(key(6)));
    uint64_t all = 0;
    for (const auto& e : fs::directory_iterator(f.path)) all += e.file_size();
    EXPECT_LE(all, 10000u);
    c.keep(key(7), file(std::string(9000, 'x')));   // one that would push the rest out
    c.settle();
    EXPECT_FALSE(c.find(key(7)));
}

TEST(WebCache, ADiskNearlyFullIsLeftAlone) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, uint64_t{1} << 60));
    c.keep(kKey, file("x"));
    c.settle();
    EXPECT_EQ(f.files(), 0u);
}

TEST(WebCache, Cleared) {
    Folder f;
    WebCache c;
    ASSERT_TRUE(c.open(f.path, WebCache::kMaxBytes, 0));
    for (int i = 0; i < 50; ++i) c.keep({"s", "https://a/" + std::to_string(i), "file"}, file(std::string(100000, 'x')));
    EXPECT_TRUE(c.clear());   // those still to be written too
    c.settle();
    EXPECT_EQ(f.files(), 0u);
    c.keep(kKey, file("x"));
    c.settle();
    EXPECT_TRUE(c.find(kKey));
}

TEST(WebCache, WithoutAFolderNothingIsKept) {
    WebCache c;
    c.keep(kKey, file("x"));
    c.freshen(kKey, 5);
    c.settle();
    EXPECT_FALSE(c.find(kKey));
    EXPECT_TRUE(c.clear());
    EXPECT_FALSE(c.open("/dev/null/web"));
}

// ── site_storage.h: what sites' scripts keep with localStorage ───────────────

namespace {
std::string set(const std::u16string& k, const std::u16string& v) {
    std::string out;
    fbx::shared::site_storage::encode(out, 'S', k, v);
    return out;
}
std::string change(char op, const std::u16string& k = {}) {
    std::string out;
    fbx::shared::site_storage::encode(out, op, k, {});
    return out;
}
const std::string kPage = "https://example.com/a?b#c";
}  // namespace

TEST(SiteStorage, EachAddressHasItsOwnFile) {
    EXPECT_EQ(SiteStorage::nameOf("HTTPS://Www.Example.com:443/a/../b"), "https~www.example.com");
    EXPECT_EQ(SiteStorage::nameOf("http://localhost:8000?x"), "http~localhost~8000");
    EXPECT_NE(SiteStorage::nameOf("http://example.com/"), SiteStorage::nameOf("https://example.com/"));
    EXPECT_NE(SiteStorage::nameOf("http://a_80.example.com/"), SiteStorage::nameOf("http://a.example.com:80/"));
    for (const char* none : {"file:///a", "http://", "http://a/b@c", "http://../x", "http://a%2fb/", "http://u@h/", "http://[::1]/", "http://h:x/", "about:blank", ""})
        if (const std::string n = SiteStorage::nameOf(none); !n.empty()) EXPECT_TRUE(n.starts_with("http~") && n.find('/') == std::string::npos) << none;
    EXPECT_EQ(SiteStorage::nameOf("http://" + std::string(300, 'a')), "");
}

TEST(SiteStorage, KeptForTheNextRunByAddress) {
    Folder f;
    {
        SiteStorage s;
        ASSERT_TRUE(s.open(f.path));
        EXPECT_EQ(s.read(kPage), "");
        EXPECT_TRUE(s.apply(kPage, set(u"k", u"\uAC00") + set(u"gone", u"1") + change('D', u"gone")));
        EXPECT_TRUE(s.apply(kPage, set(u"half", std::u16string(1, char16_t(0xD800)))));   // (within the second: save() writes it)
        EXPECT_EQ(s.read("http://example.com/"), "");
        EXPECT_EQ(s.read("https://example.com:8443/"), "");
        s.save(true);
        struct stat st{};
        ASSERT_EQ(::stat((f.path / "https~example.com").c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, 0600);
        ASSERT_EQ(::stat(f.path.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, 0700);
        EXPECT_EQ(f.files(), 1u);
    }
    SiteStorage s;
    ASSERT_TRUE(s.open(f.path));
    EXPECT_EQ(s.read("https://EXAMPLE.com/elsewhere"), set(u"half", std::u16string(1, char16_t(0xD800))) + set(u"k", u"\uAC00"));
    EXPECT_TRUE(s.apply(kPage, change('C')));
    s.save(true);
    EXPECT_EQ(f.files(), 0u);   // nothing kept: no file
    EXPECT_TRUE(s.apply(kPage, set(u"k", u"v")));
    EXPECT_TRUE(s.clear());
    s.save(true);
    EXPECT_EQ(f.files(), 0u);
    EXPECT_EQ(s.read(kPage), "");
}

TEST(SiteStorage, WhatIsWrongOrTooMuchIsRefusedWhole) {
    Folder f;
    SiteStorage s;
    EXPECT_FALSE(s.read(kPage));   // no folder yet
    EXPECT_FALSE(s.apply(kPage, set(u"k", u"v")));
    ASSERT_TRUE(s.open(f.path));
    EXPECT_TRUE(s.apply(kPage, set(u"k", u"v")));
    const std::string whole = set(u"a", u"bcd");
    for (size_t n = 1; n < whole.size(); ++n) EXPECT_FALSE(s.apply(kPage, set(u"x", u"y") + whole.substr(0, n))) << n;
    EXPECT_FALSE(s.apply(kPage, "Q"));
    EXPECT_FALSE(s.apply(kPage, std::string("S\xff\xff\xff\xff", 5)));
    EXPECT_FALSE(s.apply(kPage, set(u"x", u"y") + set(u"big", std::u16string(fbx::shared::site_storage::kMaxUnits, u'z'))));
    EXPECT_EQ(s.read(kPage), set(u"k", u"v"));
    EXPECT_FALSE(s.apply("file:///a", set(u"k", u"v")));
    s.save(true);
    // A damaged file: as if there were none.
    std::ofstream(f.path / "https~example.com", std::ios::binary) << "S\x05";
    SiteStorage again;
    ASSERT_TRUE(again.open(f.path));
    EXPECT_EQ(again.read(kPage), "");
}

TEST(SiteStorage, TheLongestUnusedGoFirst) {
    Folder f;
    SiteStorage s;
    ASSERT_TRUE(s.open(f.path, 5000));
    for (const char* host : {"a", "b"}) {
        EXPECT_TRUE(s.apply(std::string("https://") + host + "/", set(u"k", std::u16string(1000, u'x'))));
        const struct timespec then[2] = {{host[0], 0}, {host[0], 0}};   // long ago, `a` the longer
        ::utimensat(AT_FDCWD, (f.path / (std::string("https~") + host)).c_str(), then, 0);
    }
    EXPECT_TRUE(s.apply("https://c/", set(u"k", std::u16string(1000, u'x'))));
    EXPECT_EQ(s.read("https://a/"), "");
    EXPECT_NE(s.read("https://b/"), "");
    EXPECT_NE(s.read("https://c/"), "");
}

// IndexedDB's records on disk (site_database.h), asked as xweb's script_idb.h does.
namespace {
std::string num(uint32_t v) {
    std::string o;
    for (int i = 0; i < 4; ++i) o += static_cast<char>((v >> (8 * i)) & 0xFF);
    return o;
}
std::string part(std::string_view v) { return num(static_cast<uint32_t>(v.size())) + std::string(v); }
std::string put(std::string_view space, std::string_view key, std::string_view value) { return "S" + part(space) + part(key) + part(value); }
std::string range(std::string_view lo, std::string_view hi, char flags = 0, uint32_t limit = 0) { return "R" + part("s") + part(lo) + part(hi) + flags + num(limit); }
std::string records(bool more, std::vector<std::pair<std::string_view, std::string_view>> all) {
    std::string o(1, static_cast<char>(more));
    o += num(static_cast<uint32_t>(all.size()));
    for (const auto& [k, v] : all) o += part(k) + part(v);
    return o;
}
std::string count(std::string_view space) { return "N" + part(space) + part("") + part(""); }
}  // namespace

TEST(SiteDatabases, RecordsInOrderByAddressForTheNextRun) {
    Folder f;
    const std::string page = "https://example.com/a", other = "https://example.org/";
    using namespace std::string_view_literals;
    {
        SiteDatabases d;
        ASSERT_TRUE(d.open(f.path, 0));
        EXPECT_EQ(d.ask(page, count("s")), num(0));
        EXPECT_EQ(f.files(), 0u);   // (only asked: nothing's made)
        EXPECT_EQ(d.ask(page, "W" + num(4) + put("s", "\xFF", "last") + put("s", "a\0"sv, "two") + put("s", "a", "") + put("t", "a", "elsewhere")), "");
        EXPECT_EQ(d.ask(page, range("", "")), records(false, {{"a", ""}, {"a\0"sv, "two"}, {"\xFF", "last"}}));
        EXPECT_EQ(d.ask(page, range("a", "\xFF", 1, 1)), records(true, {{"a\0"sv, "two"}}));
        EXPECT_EQ(d.ask(page, range("a\0"sv, "", 2)), records(false, {{"a\0"sv, ""}, {"\xFF", ""}}));
        EXPECT_EQ(d.ask(other, count("s")), num(0));
        struct stat st{};
        ASSERT_EQ(::stat((f.path / "https~example.com").c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, 0600);
    }
    SiteDatabases d;
    ASSERT_TRUE(d.open(f.path, 0));
    EXPECT_EQ(d.ask(page, "M" + part("s") + num(2) + part("a\0"sv) + part("b")), "\1" + part("two") + std::string(1, '\0'));
    EXPECT_EQ(d.ask(page, "W" + num(2) + "D" + part("s") + part("a") + "X" + part("t")), "");
    EXPECT_EQ(d.ask(page, count("s")), num(2));
    EXPECT_EQ(d.ask(page, count("t")), num(0));
    EXPECT_TRUE(d.clear());
    EXPECT_EQ(f.files(), 0u);
    EXPECT_EQ(d.ask(page, count("s")), num(0));
}

TEST(SiteDatabases, ATurnAndARecordWithIt) {
    Folder f;
    const std::string page = "https://example.com/", other = "https://example.org/";
    const auto turn = [](std::string_view token, char mode) { return "L" + part(token) + part("d") + mode + num(1) + part("s") + part("m") + part("d"); };
    SiteDatabases d;
    ASSERT_TRUE(d.open(f.path, 0));
    EXPECT_EQ(d.ask(page, turn("a", 1)), "\1" + std::string(1, '\0'));
    EXPECT_EQ(f.files(), 0u);
    EXPECT_EQ(d.ask(page, turn("b", 1)), std::string(1, '\0'));
    EXPECT_NE(d.ask(other, turn("b", 1)), std::string(1, '\0'));   // (another address: nothing to do with it)
    EXPECT_EQ(d.ask(page, "W" + num(1) + put("m", "d", "said")), "");
    EXPECT_EQ(d.ask(page, "U" + part("a")), "");
    EXPECT_EQ(d.ask(page, turn("b", 1)), "\1\1" + part("said"));
    EXPECT_FALSE(d.ask(page, turn("c", 3)));
}

TEST(SiteDatabases, AllOfAChangeOrNone) {
    Folder f;
    const std::string page = "https://example.com/";
    {
        SiteDatabases d;
        ASSERT_TRUE(d.open(f.path, 0));
        EXPECT_TRUE(d.ask(page, "W" + num(1) + put("s", "k", "v")));
        EXPECT_FALSE(d.ask(page, "W" + num(2) + put("s", "new", "v") + "S" + part("s")));
        EXPECT_FALSE(d.ask(page, "W" + num(1) + put("s", "new", "v") + "more"));
        EXPECT_FALSE(d.ask(page, "W" + num(1) + "Z" + part("s")));
        EXPECT_FALSE(d.ask(page, "?"));
        EXPECT_FALSE(d.ask("file:///etc/passwd", count("s")));
        EXPECT_EQ(d.ask(page, count("s")), num(1));
    }
    {
        SiteDatabases full;   // (a disk that must keep more free than there is)
        ASSERT_TRUE(full.open(f.path, UINT64_MAX / 2));
        EXPECT_FALSE(full.ask(page, "W" + num(1) + put("s", "new", "v")));
        EXPECT_EQ(full.ask(page, count("s")), num(1));
    }
    // A damaged file: as if there were none. Another's file through a link: never.
    std::ofstream(f.path / "https~example.com", std::ios::trunc) << std::string(9000, 'x');
    fs::create_symlink("/dev/null", f.path / "https~example.org");
    SiteDatabases d;
    ASSERT_TRUE(d.open(f.path, 0));
    EXPECT_EQ(d.ask(page, count("s")), num(0));
    EXPECT_TRUE(d.ask(page, "W" + num(1) + put("s", "k", "v")));
    EXPECT_FALSE(d.ask("https://example.org/", "W" + num(1) + put("s", "k", "v")));
}
