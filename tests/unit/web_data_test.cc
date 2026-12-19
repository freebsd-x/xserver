// The Browser's bookmarks and history (web_data.h): kept fields, the file's lines, visits,
// and what's suggested for what's typed.
#include "xserver/web_data.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::webdata;

TEST(WebData, CleanKeepsFieldsApart) {
    EXPECT_EQ(clean("a\tb\nc\rd", 100), "a b c d");
    EXPECT_EQ(clean("title   ", 100), "title");
    // Cut at the most, never inside a UTF-8 character (한 is three bytes).
    EXPECT_EQ(clean("ab\xED\x95\x9C", 4), "ab");
}

TEST(WebData, OnlyPagesThatAreSomewhere) {
    EXPECT_TRUE(keepable("https://example.com/"));
    EXPECT_TRUE(keepable("http://example.com/a"));
    EXPECT_FALSE(keepable("about:blank"));
    EXPECT_FALSE(keepable("data:text/html,hi"));
    EXPECT_FALSE(keepable("https://" + std::string(kMostUrl, 'a')));
}

TEST(WebData, WrittenAndReadBack) {
    std::vector<Entry> all{{"https://a.example/", "A page", 100, 3}, {"https://b.example/x?y=1", "", 200, 1}};
    const auto back = read(write(all));
    ASSERT_EQ(back.size(), 2u);
    EXPECT_EQ(back[0].url, "https://a.example/");
    EXPECT_EQ(back[0].title, "A page");
    EXPECT_EQ(back[0].last, 100u);
    EXPECT_EQ(back[0].visits, 3u);
    EXPECT_EQ(back[1].url, "https://b.example/x?y=1");
    // A line that isn't a page is passed over; the rest is still read.
    EXPECT_EQ(read("javascript:alert(1)\tx\t1\t1\nhttps://c.example/\tC\t5\t2\n").size(), 1u);
}

TEST(WebData, VisitMovesToTheFrontAndCounts) {
    std::vector<Entry> h;
    visit(h, "https://a.example/", "A", 10);
    visit(h, "https://b.example/", "B", 20);
    visit(h, "https://a.example/", "", 30);           // (a title not known yet keeps the old one)
    ASSERT_EQ(h.size(), 2u);
    EXPECT_EQ(h[0].url, "https://a.example/");
    EXPECT_EQ(h[0].title, "A");
    EXPECT_EQ(h[0].visits, 2u);
    EXPECT_EQ(h[0].last, 30u);
    visit(h, "about:blank", "x", 40);                 // not kept
    EXPECT_EQ(h.size(), 2u);
}

TEST(WebData, HistoryKeepsTheNewest) {
    std::vector<Entry> h;
    for (size_t i = 0; i < kMostHistory + 10; ++i) visit(h, "https://e.example/" + std::to_string(i), "", i);
    EXPECT_EQ(h.size(), kMostHistory);
    EXPECT_EQ(h.front().url, "https://e.example/" + std::to_string(kMostHistory + 9));
}

TEST(WebData, MatchesEveryWordInAddressOrTitle) {
    const Entry e{"https://www.freebsd.org/handbook", "FreeBSD Handbook", 0, 0};
    EXPECT_TRUE(matches(e, "freebsd"));
    EXPECT_TRUE(matches(e, "HANDBOOK free"));
    EXPECT_FALSE(matches(e, "freebsd linux"));
}

TEST(WebData, SuggestionsBestFirst) {
    const uint64_t now = 100 * 86400;
    std::vector<Entry> bookmarks{{"https://news.example/", "News", now, 0}};
    std::vector<Entry> history{{"https://github.com/freebsd", "FreeBSD on GitHub", now, 30},
                               {"https://www.gitlab.com/", "GitLab", now - 300 * 86400, 1},
                               {"https://news.example/", "News", now, 5},
                               {"https://docs.example/git", "About git", now, 2}};
    auto s = suggest(bookmarks, history, "git", 5, now);
    ASSERT_EQ(s.size(), 3u);
    EXPECT_EQ(s[0].url, "https://github.com/freebsd");   // begins with it, often gone to
    EXPECT_EQ(s[1].url, "https://www.gitlab.com/");      // begins with it ("www." aside)
    EXPECT_EQ(s[2].url, "https://docs.example/git");     // only has it
    s = suggest(bookmarks, history, "news", 5, now);
    ASSERT_EQ(s.size(), 1u);                              // once, as the bookmark
    EXPECT_TRUE(s[0].bookmark);
    EXPECT_TRUE(suggest(bookmarks, history, "  ", 5, now).empty());
    EXPECT_EQ(suggest(bookmarks, history, "e", 2, now).size(), 2u);
}
