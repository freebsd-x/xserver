// The window the Assistant may look at: which one, when it may be captured, and what's
// done to its picture and its title.
#include "xserver/assistant_look.h"

#include <gtest/gtest.h>
#include <map>

namespace look = fbx::xserver::look;
using look::Seen;

namespace {
Seen app(uint32_t id, uint32_t gen = 1, uint32_t born = 1) {
    Seen s;
    s.id = id;
    s.born = born;
    s.gen = gen;
    s.app_window = true;
    s.shown = true;
    return s;
}
}  // namespace

TEST(AssistantLook, OnlyAnAppsOwnShownWindow) {
    EXPECT_TRUE(look::mayLook(app(1)));
    Seen s = app(1);
    s.app_window = false;                  // the shell's, a layer, a pop-up
    EXPECT_FALSE(look::mayLook(s));
    s = app(1);
    s.shown = false;                       // minimised, a hidden tab, another workspace
    EXPECT_FALSE(look::mayLook(s));
    s = app(1);
    s.system = true;                       // the lock screen, sign-in, prompts: the desktop's own
    EXPECT_FALSE(look::mayLook(s));
    s = app(1);
    s.asker = true;                        // the Assistant's own window
    EXPECT_FALSE(look::mayLook(s));
}

TEST(AssistantLook, TheLastFocusedBeforeTheAssistant) {
    look::Focus f;
    std::map<uint32_t, Seen> windows = {{10, app(10)}, {20, app(20)}, {30, app(30)}};
    windows[30].asker = true;              // the Assistant, focused last
    const auto seen = [&](uint32_t id) -> std::optional<Seen> {
        const auto it = windows.find(id);
        return it == windows.end() ? std::nullopt : std::optional(it->second);
    };
    EXPECT_FALSE(look::choose(f, seen));   // nothing focused yet
    f.note(10, 1);
    f.note(20, 1);
    f.note(30, 1);
    ASSERT_TRUE(look::choose(f, seen));
    EXPECT_EQ(look::choose(f, seen)->id, 20u);
    f.note(10, 1);                         // focused again: the newest
    f.note(30, 1);
    EXPECT_EQ(look::choose(f, seen)->id, 10u);
    windows.erase(10);                     // closed: the one before it
    EXPECT_EQ(look::choose(f, seen)->id, 20u);
    windows[10] = app(10, 9, 9);           // its id used again by a window never focused: not it
    EXPECT_EQ(look::choose(f, seen)->id, 20u);
    windows[20].system = true;             // never one of the desktop's own
    EXPECT_FALSE(look::choose(f, seen));
}

TEST(AssistantLook, FocusKeepsAFew) {
    look::Focus f;
    for (uint32_t id = 1; id <= 40; ++id) f.note(id, id);
    EXPECT_EQ(f.had().size(), look::Focus::kKept);
    EXPECT_EQ(f.had().back().id, 40u);
    f.note(40, 40);
    EXPECT_EQ(f.had().size(), look::Focus::kKept);
    f.note(40, 41);                        // a new window with that id: one entry, the new one
    EXPECT_EQ(f.had().size(), look::Focus::kKept);
    EXPECT_EQ(f.had().back().born, 41u);
    f.forget(40);
    EXPECT_EQ(f.had().back().id, 39u);
}

TEST(AssistantLook, CapturedOnlyIfStillTheSame) {
    EXPECT_EQ(look::still(app(5, 7), 7), look::Still::Ok);
    EXPECT_EQ(look::still(std::nullopt, 7), look::Still::Gone);          // closed
    EXPECT_EQ(look::still(app(5, 8), 7), look::Still::Changed);          // a new title, or a new window with its id
    Seen hidden = app(5, 7);
    hidden.shown = false;
    EXPECT_EQ(look::still(hidden, 7), look::Still::NotAllowed);          // minimised since
}

TEST(AssistantLook, PicturesMadeSmaller) {
    // 4000 x 1000, every pixel (10, 20, 30, 255): 1568 x 392, the same colour.
    const uint32_t w = 4000, h = 1000;
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < px.size(); i += 4) { px[i] = 10; px[i + 1] = 20; px[i + 2] = 30; px[i + 3] = 255; }
    uint32_t ow = 0, oh = 0;
    const auto out = look::scaledDown(px.data(), w, h, w * 4, 1568, ow, oh);
    EXPECT_EQ(ow, 1568u);
    EXPECT_EQ(oh, 392u);
    ASSERT_EQ(out.size(), static_cast<size_t>(ow) * oh * 4);
    EXPECT_EQ(out[0], 10);
    EXPECT_EQ(out[out.size() - 2], 30);
    // Two pixels, black and white, into one: grey.
    const uint8_t two[8] = {0, 0, 0, 0, 255, 255, 255, 255};
    const auto grey = look::scaledDown(two, 2, 1, 8, 1, ow, oh);
    EXPECT_EQ(ow, 1u);
    EXPECT_EQ(grey[0], 128);
    // Small enough already: as it is.
    const auto same = look::scaledDown(two, 2, 1, 8, 1568, ow, oh);
    EXPECT_EQ(ow, 2u);
    EXPECT_EQ(same[4], 255);
}

TEST(AssistantLook, TitlesLoggedAsData) {
    EXPECT_EQ(look::logged("Inbox \xE2\x80\x94 Mail"), "Inbox \xE2\x80\x94 Mail");
    EXPECT_EQ(look::logged("a\nb\x1b[2J"), "a\\x0Ab\\x1B[2J");
    const std::string longer(200, 'x');
    EXPECT_EQ(look::logged(longer), std::string(120, 'x') + "\xE2\x80\xA6");
    std::string korean;
    for (int i = 0; i < 50; ++i) korean += "\xEC\x95\x88";   // 안, three bytes each
    const std::string cut = look::logged(korean);
    EXPECT_EQ(cut.substr(0, 120), korean.substr(0, 120));    // (whole characters only)
}

TEST(AssistantLook, OneCaptureAtATimeAndASecondApart) {
    look::Pace p;
    EXPECT_TRUE(p.start(1000));
    EXPECT_FALSE(p.start(5000));           // one is being taken
    p.done();
    EXPECT_TRUE(p.start(5000));
    p.done();
    EXPECT_FALSE(p.start(5500));           // less than a second after
    EXPECT_TRUE(p.start(6000));
}

TEST(AssistantLook, NoLargerThanTheScreens) {
    EXPECT_TRUE(look::sizeOk(1200, 820, 1920));
    EXPECT_TRUE(look::sizeOk(1920, 1080, 1920));
    EXPECT_FALSE(look::sizeOk(16384, 800, 1920));
    EXPECT_FALSE(look::sizeOk(0, 800, 1920));
}

TEST(AssistantLook, MarksThatTurnTextAroundEscaped) {
    EXPECT_EQ(look::logged("Inbox\xE2\x80\xAEgpj.exe"), "Inbox\\u{202E}gpj.exe");         // right-to-left override
    EXPECT_EQ(look::logged("a\xE2\x81\xA6" "b\xE2\x80\xA8" "c"), "a\\u{2066}b\\u{2028}c");   // isolate, line separator
    EXPECT_EQ(look::logged("\xE2\x80\x94"), "\xE2\x80\x94");                              // a dash stays
}
