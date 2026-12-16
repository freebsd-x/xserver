// The notifications there are: what's kept, for how long, and how they come back from
// the disk.
#include "xserver/notice_book.h"
#include <gtest/gtest.h>

using fbx::xserver::Notice;
using fbx::xserver::NoticeBook;

namespace {
Notice notice(const char* app, const char* title, int64_t when = 100) {
    Notice n;
    n.app = app;
    n.title = title;
    n.when = when;
    return n;
}
}  // namespace

TEST(NoticeBook, KeptUntilCleared) {
    NoticeBook b;
    const uint32_t one = b.add(notice("Mail", "Hello")), two = b.add(notice("Calendar", "Lunch"));
    EXPECT_NE(one, two);
    EXPECT_EQ(b.unseen(), 2u);
    EXPECT_TRUE(b.see());
    EXPECT_FALSE(b.see());
    EXPECT_EQ(b.unseen(), 0u);
    EXPECT_EQ(b.all().size(), 2u);
    EXPECT_TRUE(b.clear(one));
    EXPECT_FALSE(b.clear(one));
    EXPECT_EQ(b.all().size(), 1u);
}

TEST(NoticeBook, TheSameAgainIsOne) {
    NoticeBook b;
    b.add(notice("Disk", "Nearly full"));
    b.add(notice("Mail", "Hello"));
    b.add(notice("Disk", "Nearly full", 200));
    ASSERT_EQ(b.all().size(), 2u);
    EXPECT_EQ(b.all().back().when, 200);
}

TEST(NoticeBook, OneAppDoesntPushOutTheOthers) {
    NoticeBook b;
    b.add(notice("Mail", "Hello"));
    for (int i = 0; i < 500; ++i) b.add(notice("Noisy", std::to_string(i).c_str()));
    EXPECT_EQ(b.all().size(), NoticeBook::kMostOfOne + 1);
    EXPECT_EQ(b.all().front().title, "Hello");
    for (int i = 0; i < 500; ++i) b.add(notice(std::to_string(i).c_str(), "x"));
    EXPECT_EQ(b.all().size(), NoticeBook::kMost);
}

TEST(NoticeBook, PutOff) {
    NoticeBook b;
    const uint32_t id = b.add(notice("Mail", "Hello"));
    b.see();
    EXPECT_TRUE(b.snooze(id, 1000));
    EXPECT_FALSE(b.snooze(id + 1, 1000));
    EXPECT_EQ(b.text(false), "");
    EXPECT_FALSE(b.clearOf(""));                         // asked for: "Clear All" leaves it
    EXPECT_TRUE(b.due(999).empty());
    const auto back = b.due(1000);
    ASSERT_EQ(back.size(), 1u);
    EXPECT_EQ(back[0].id, id);
    EXPECT_EQ(back[0].when, 1000);
    EXPECT_EQ(b.unseen(), 1u);
    EXPECT_TRUE(b.due(2000).empty());
}

TEST(NoticeBook, ClearedByApp) {
    NoticeBook b;
    b.add(notice("Mail", "1"));
    b.add(notice("Mail", "2"));
    b.add(notice("Clock", "3"));
    EXPECT_TRUE(b.clearOf("Mail"));
    ASSERT_EQ(b.all().size(), 1u);
    EXPECT_TRUE(b.clearOf(""));
    EXPECT_TRUE(b.all().empty());
}

TEST(NoticeBook, BackFromTheDisk) {
    NoticeBook b;
    Notice n = notice("Mail", "두 줄\nand a = sign");
    n.message = "back\\slash";
    n.opens = "/usr/local/bin/mail_app";
    n.what = "mail:1|42";
    b.add(n);
    const uint32_t later = b.add(notice("Clock", "Later"));
    b.snooze(later, 5000);
    b.muted = {"Noisy", "=odd\n"};
    NoticeBook again;
    again.read(b.text(true));
    EXPECT_EQ(again.all(), b.all());
    EXPECT_EQ(again.muted, b.muted);
    // New ones don't take an old one's number.
    EXPECT_GT(again.add(notice("Mail", "New")), later);
}

TEST(NoticeBook, AnythingOnTheDisk) {
    NoticeBook b;
    b.read("rubbish\n+\nid=0\ntitle=x\n+\nid=99999999999\n+\nid=7\nwhen=-5\nuntil=x\ntitle=" + std::string(500, 'a') + "\n+\nid=7\ntitle=twice\n+\n");
    ASSERT_EQ(b.all().size(), 1u);
    EXPECT_EQ(b.all()[0].title.size(), 47u);
    EXPECT_EQ(b.all()[0].when, 0);
}
