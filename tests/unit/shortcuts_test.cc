// The desktop's shortcuts (shortcuts.h): one meaning for each combination, one combination
// for each, and one switched off means nothing.
#include "xserver/remote_input.h"
#include "xserver/shortcuts.h"

#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <tuple>

using namespace fbx::xserver::shortcuts;
using T = fbx::shared::InputEventType;

namespace {
constexpr uint32_t kShift = 1, kCtrl = 2, kAlt = 4, kSuper = 8;
struct AllOn {
    AllOn() { g_disabled = 0; }
    ~AllOn() { g_disabled = 0; }
};
}  // namespace

TEST(Shortcuts, NoTwoShareTheirKeysOnTheList) {
    std::set<std::string> keys;
    for (const auto& d : kAll) EXPECT_TRUE(keys.insert(d.binding).second) << d.binding;
}

TEST(Shortcuts, EachDoesOneThingAndNoTwoKeysTheSame) {
    AllOn on;
    std::map<std::tuple<Id, T, int, int>, uint32_t> done_by;
    std::set<Id> seen{kLauncher};   // (Super alone: SuperTap's)
    for (uint32_t mods : {0u, kAlt, kAlt | kShift, kSuper, kSuper | kShift})
        for (uint32_t key = 0; key < 256; ++key) {
            const Meaning m = meaningOf(key, mods);
            if (!m) continue;
            seen.insert(m.id);
            const auto [at, fresh] = done_by.try_emplace({m.id, m.type, m.a, m.b}, key);
            EXPECT_TRUE(fresh || at->second == key) << "keys " << key << " and " << at->second;
        }
    EXPECT_EQ(seen.size(), static_cast<size_t>(kCount));   // each on the list has its keys
}

TEST(Shortcuts, WhatShiftChanges) {
    AllOn on;
    EXPECT_EQ(meaningOf(38, kSuper).id, kLock);             // Super+L; with Shift it locked too
    EXPECT_EQ(meaningOf(38, kSuper | kShift).id, kTiling);
    EXPECT_EQ(meaningOf(35, kSuper).id, kAssistant);
    EXPECT_EQ(meaningOf(35, kSuper | kShift).id, kTiling);
    EXPECT_EQ(meaningOf(105, kSuper).type, T::SnapWindow);
    EXPECT_EQ(meaningOf(105, kSuper | kShift).type, T::MoveWindowToOutput);
    EXPECT_EQ(meaningOf(15, kAlt | kShift).b, -1);
    EXPECT_EQ(meaningOf(32, kSuper).id, kDesktop);
    EXPECT_EQ(meaningOf(33, kSuper).id, kFiles);
    EXPECT_EQ(meaningOf(31, kSuper).id, kSettings);
    EXPECT_EQ(meaningOf(2, kSuper).a, 0);                   // Super+1: the first workspace
    EXPECT_EQ(meaningOf(10, kSuper).a, 8);
    EXPECT_EQ(meaningOf(4, kSuper | kShift).a, -6);         // Super+Shift+3: with the window
    EXPECT_EQ(meaningOf(4, kSuper | kShift).b, 2);
    EXPECT_EQ(meaningOf(10, kSuper).a, 8);
}

TEST(Shortcuts, TypingAndTheAppsOwnKeysArentTheDesktops) {
    AllOn on;
    for (uint32_t mods : {0u, kShift, kCtrl, kCtrl | kShift, kAlt, kCtrl | kAlt})
        for (uint32_t key = 0; key < 256; ++key)
            if (key != 99 && !(key == 15 && (mods & kAlt))) EXPECT_FALSE(meaningOf(key, mods)) << key << " with " << mods;
}

TEST(Shortcuts, OneSwitchedOffIsTheApps) {
    AllOn on;
    setEnabled(kClipboard, false);
    EXPECT_FALSE(meaningOf(47, kSuper));
    setEnabled(kLock, false);
    EXPECT_FALSE(meaningOf(38, kSuper));
    EXPECT_EQ(meaningOf(38, kSuper | kShift).id, kTiling);
    setEnabled(kSnap, false);
    EXPECT_FALSE(meaningOf(105, kSuper));
    EXPECT_FALSE(meaningOf(105, kSuper | kShift));
}

// ── A visitor's keys and mouse (Remote Desktop) ─────────────────────────────

namespace {
using fbx::xserver::RemoteInput;
using RT = fbx::shared::InputEventType;
constexpr uint32_t kShiftL = 0xFFE1, kCtrlL = 0xFFE3, kAltL = 0xFFE9, kSuperL = 0xFFEB, kTab = 0xFF09, kDel = 0xFFFF;

struct Visitor {
    RemoteInput in;
    RemoteInput::Clock::time_point now{std::chrono::seconds(100)};
    std::vector<RemoteInput::Event> down(uint32_t sym) { return in.key(sym, true, now += std::chrono::milliseconds(20)); }
    std::vector<RemoteInput::Event> up(uint32_t sym) { return in.key(sym, false, now += std::chrono::milliseconds(20)); }
};
}  // namespace

TEST(RemoteInput, EveryCharacterHasItsKey) {
    for (uint32_t c = 0x20; c < 0x7F; ++c) {
        const auto k = RemoteInput::keyOf(c);
        EXPECT_NE(k.code, 0u) << static_cast<char>(c);
        EXPECT_EQ(k.ch, static_cast<int32_t>(c));
    }
    EXPECT_EQ(RemoteInput::keyOf('a').code, 30u);
    EXPECT_EQ(RemoteInput::keyOf('m').code, 50u);
    EXPECT_EQ(RemoteInput::keyOf('/').code, 53u);
    EXPECT_EQ(RemoteInput::keyOf('\\').code, 43u);
    EXPECT_EQ(RemoteInput::keyOf('`').code, 41u);
    EXPECT_TRUE(RemoteInput::keyOf('?').shift);
    EXPECT_EQ(RemoteInput::keyOf(0xFFB7).ch, '7');
    EXPECT_EQ(RemoteInput::keyOf(0x1000AC00).code, 0u);
}

TEST(RemoteInput, KeysCarryTheModifiersHeld) {
    Visitor v;
    EXPECT_EQ(v.down(kCtrlL).back().m.modifiers_, 2u);
    const auto c = v.down('c');
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0].m.type_, RT::KeyPress);
    EXPECT_EQ(c[0].m.value_a_, 46);
    EXPECT_EQ(c[0].m.value_b_, 1);
    EXPECT_EQ(c[0].m.modifiers_, 2u) << "Ctrl+C typed a c";
    EXPECT_TRUE(v.down('c').empty()) << "its own repeat";
    EXPECT_EQ(v.up('c').at(0).m.value_b_, 0);
    (void)v.up(kCtrlL);
    EXPECT_EQ(v.down('c').at(0).m.modifiers_, 0u);
}

TEST(RemoteInput, ACapitalWithoutShift) {
    Visitor v;
    EXPECT_EQ(v.down('R').at(0).m.modifiers_, 1u);
    (void)v.up('R');
    (void)v.down(kCtrlL);
    EXPECT_EQ(v.down('C').at(0).m.modifiers_, 2u) << "with Caps Lock on";
    // Let go after Shift was: it comes as the small letter, and is the same key.
    Visitor w;
    (void)w.down(kShiftL);
    (void)w.down('A');
    (void)w.up(kShiftL);
    EXPECT_EQ(w.up('a').at(0).m.value_a_, 30);
    EXPECT_EQ(w.down('a').size(), 1u);
}

TEST(RemoteInput, TheDesktopsShortcuts) {
    Visitor v;
    (void)v.down(kAltL);
    auto got = v.down(kTab);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].m.type_, RT::CycleFocus);
    (void)v.up(kTab);
    got = v.up(kAltL);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].m.type_, RT::SwitcherDismiss);
    (void)v.down(kSuperL);
    EXPECT_EQ(v.up(kSuperL).at(0).m.type_, RT::LauncherToggle);
    (void)v.down(kCtrlL);
    (void)v.down(kAltL);
    got = v.down(kDel);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].m.type_, RT::SecureMenu);
}

TEST(RemoteInput, ThePointerIsAtAPlace) {
    Visitor v;
    auto got = v.in.pointer(0, 300, 200);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_TRUE(got[0].at);
    EXPECT_EQ(got[0].m.value_a_, 300);
    EXPECT_TRUE(v.in.pointer(0, 300, 200).empty());
    (void)v.down(kCtrlL);
    got = v.in.pointer(1, 300, 200);                 // a click: the place is said again
    ASSERT_EQ(got.size(), 2u);
    EXPECT_TRUE(got[0].at);
    EXPECT_EQ(got[1].m.value_a_, 272);
    EXPECT_EQ(got[1].m.modifiers_, 2u);
    got = v.in.pointer(1 | 0x10, 300, 200);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[1].m.type_, RT::MouseWheel);
    EXPECT_GT(got[1].m.value_b_, 0);
}

TEST(RemoteInput, WhatItHeldIsLetGoWhenItLeaves) {
    Visitor v;
    (void)v.down(kCtrlL);
    (void)v.down('a');
    (void)v.in.pointer(1, 10, 10);
    const auto got = v.in.gone();
    ASSERT_EQ(got.size(), 4u);
    EXPECT_EQ(got[1].m.type_, RT::MouseButton);
    EXPECT_EQ(got[1].m.value_b_, 0);
    EXPECT_EQ(got[2].m.value_b_, 0);
    EXPECT_EQ(got[3].m.value_b_, 0);
    EXPECT_EQ(v.in.modifiers(), 0u);
    EXPECT_TRUE(v.in.gone().empty());
}
