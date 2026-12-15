// Hanja conversion (hanja.h) and the messages that carry composing text (ime_text.h).
#include "shared/ime_text.h"
#include "xserver/hanja.h"

#include <gtest/gtest.h>
#include <fstream>
#include <iterator>
#include <string>

using namespace fbx::xserver;
using fbx::shared::ImeText;
using fbx::shared::imeMessages;
using T = fbx::shared::InputEventType;

namespace {
const std::string kDict =
    "# header: with a colon\n\n"
    "가:家:집 가\n가:歌:노래 가\n국:國:나라 국\n한:韓:나라 이름 한\n한:漢:한수 한\n한국:韓國:대한민국\n한국:寒菊:\n한국어:韓國語:\n";
}

TEST(Hanja, FindsAReadingsEntriesInOrder) {
    auto c = hanja::lookup(kDict, "한");
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].text, "韓"); EXPECT_EQ(c[0].note, "나라 이름 한"); EXPECT_EQ(c[1].text, "漢");
    EXPECT_EQ(hanja::lookup(kDict, "가").size(), 2u);        // the first
    EXPECT_EQ(hanja::lookup(kDict, "한국어").size(), 1u);    // the last
    for (const char* none : {"", "나", "힣", "# header", "한:韓", "a"}) EXPECT_TRUE(hanja::lookup(kDict, none).empty()) << none;
    EXPECT_TRUE(hanja::lookup("", "한").empty());
    EXPECT_EQ(hanja::lookup("한:韓", "한").size(), 1u);      // no last newline, no meaning
}

TEST(Hanja, TheLongestWordFirst) {
    auto c = hanja::choices(kDict, "나는 한국");
    ASSERT_EQ(c.size(), 3u);
    EXPECT_EQ(c[0].text, "韓國"); EXPECT_EQ(c[0].replaces, 6u);
    EXPECT_EQ(c[2].text, "國");   EXPECT_EQ(c[2].replaces, 3u);
    EXPECT_TRUE(hanja::choices(kDict, "한국 ").empty());     // nothing ends at the caret
    EXPECT_TRUE(hanja::choices(kDict, "").empty());
}

TEST(Hanja, TheWholeDictionary) {
    const char* path = std::getenv("FBX_HANJA");
    if (!path) GTEST_SKIP() << "FBX_HANJA isn't set";
    std::ifstream f(path, std::ios::binary);
    const std::string dict((std::istreambuf_iterator<char>(f)), {});
    auto c = hanja::choices(dict, "대한민국");
    ASSERT_FALSE(c.empty());
    EXPECT_EQ(c[0].text, "大韓民國");
    // Every reading is found (so it's sorted as the search needs), and none is cut short.
    std::size_t found = 0, lines = 0;
    std::string last;
    for (std::size_t at = 0; at < dict.size();) {
        const std::size_t eol = std::min(dict.find('\n', at), dict.size());
        const std::string line = dict.substr(at, eol - at);
        at = eol + 1;
        if (line.empty() || line[0] == '#') continue;
        ++lines;
        const std::string key = line.substr(0, line.find(':'));
        if (key != last) found += hanja::lookup(dict, key).size();
        last = key;
        EXPECT_LE(key.size(), hanja::kMaxReading);
    }
    EXPECT_EQ(found, lines);
}

TEST(HanjaList, KeysMoveAndChoose) {
    hanja::List l;
    EXPECT_EQ(l.key(28), hanja::List::Key::Ignored);          // closed: keys aren't its
    std::vector<hanja::Choice> items;
    for (int i = 0; i < 20; ++i) items.push_back({std::to_string(i), "", 3});
    l.open(items);
    EXPECT_EQ(l.key(103), hanja::List::Key::Moved); EXPECT_EQ(l.selected(), 19u);   // up from the first: the last
    EXPECT_EQ(l.pageSize(), 2u);
    EXPECT_EQ(l.key(4), hanja::List::Key::Moved); EXPECT_EQ(l.selected(), 19u);     // no third one on this page
    EXPECT_EQ(l.key(108), hanja::List::Key::Moved); EXPECT_EQ(l.selected(), 0u);
    EXPECT_EQ(l.key(109), hanja::List::Key::Moved); EXPECT_EQ(l.pageStart(), 9u);
    EXPECT_EQ(l.key(3), hanja::List::Key::Chosen); EXPECT_EQ(l.selected(), 10u);    // "2" on the second page
    EXPECT_FALSE(l.select(9));
    EXPECT_EQ(l.key(30), hanja::List::Key::Ignored);          // a letter
    EXPECT_EQ(l.key(1), hanja::List::Key::Closed); EXPECT_FALSE(l.isOpen());
}

TEST(ImeTextMessages, AnyLengthArrivesWhole) {
    for (const std::string& s : {std::string{}, std::string("한"), std::string("12345678"), std::string("大韓民國의 國民"), std::string(1000, 'x')}) {
        ImeText in;
        auto parts = imeMessages(T::ImeCommit, s, 9);
        for (size_t i = 0; i < parts.size(); ++i) EXPECT_EQ(in.take(parts[i]), i + 1 == parts.size());
        EXPECT_EQ(in.text(), s);
        for (const auto& p : imeMessages(T::ImePreedit, "a")) EXPECT_TRUE(in.take(p));   // the next starts afresh
        EXPECT_EQ(in.text(), "a");
        EXPECT_EQ(in.replaceFrom("abc", 3), 3u);
    }
}

TEST(ImeTextMessages, ReplacesWholeCharactersOnly) {
    ImeText in;
    for (const auto& p : imeMessages(T::ImeCommit, "韓國", 6)) (void)in.take(p);
    const std::string field = "나는 한국";
    EXPECT_EQ(in.replaceFrom(field, field.size()), field.size() - 6);
    EXPECT_EQ(in.replaceFrom("한", 3), 0u);                   // no further than the start
    EXPECT_EQ(in.replaceFrom("한국a", 7), 3u);                // would start inside 한: after it
    EXPECT_EQ(in.replaceFrom("", 5), 0u);
    fbx::shared::InputMessage odd{};
    odd.type_ = T::ImeCommit; odd.modifiers_ = 0xFF; odd.char_value_ = -5;
    EXPECT_TRUE(in.take(odd));
    EXPECT_EQ(in.text().size(), 8u);
    EXPECT_EQ(in.replaceFrom("abc", 3), 3u);
}
