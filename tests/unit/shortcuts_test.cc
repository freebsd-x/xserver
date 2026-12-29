// The desktop's shortcuts (shortcuts.h): one meaning for each combination, one combination
// for each, and one switched off means nothing.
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
