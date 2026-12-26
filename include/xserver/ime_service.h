#pragma once

#include "shared/protocol.h"
#include "xserver/hangul.h"
#include "xserver/hanja.h"
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>

namespace fbx::xserver {

class IpcSocket;

// ImeService — compositor-side input method engine.
//
// Flow:
//   1. TextInputWidget focuses → sends com.freebsdx.IME/Activate (locale=1 for Japanese).
//   2. main.cc calls ImeService::FilterKeyPress() before forwarding every KeyPress
//      to the focused client.  If the key advances a composition it is consumed and
//      NOT forwarded; instead an ImePreedit or ImeCommit InputMessage is sent back.
//   3. TextInputElement handles ImePreedit (inline preedit display) and ImeCommit
//      (UTF-8 text insertion).
//   4. TextInputWidget loses focus → sends com.freebsdx.IME/Deactivate.
//
// Built-in engines:
//   locale 0 — passthrough (no interception)
//   locale 1 — Romaji → Hiragana (full 50-on table + digraphs + double-consonant っ)
//   locale 3 — Korean 2-beolsik (hangul.h)
//
// A field that asks for no particular locale (0) gets the system default
// method (com.freebsdx.InputMethod, ConfigService "ime.default"). The 한/영 key,
// Shift+Space or Ctrl+Space toggles the focused field between Latin and that method.
//
// The 한자 key (F9 while typing Korean) turns the word before the caret into Hanja:
// the field is asked what's there (ImeQuery), and the shell shows the choices.
//
class ImeService {
public:
    // Called from main.cc immediately before routing a KeyPress to the focused client.
    // Returns true if the key was consumed by IME (caller must NOT forward the event).
    static bool FilterKeyPress(const std::shared_ptr<IpcSocket>& focused_client,
                               const shared::InputMessage& msg) noexcept;

    // What's being composed goes into the client's field now: a press of the mouse or a
    // request to close comes next, and it's part of the text.
    static void finishTyping(const std::shared_ptr<IpcSocket>& client) noexcept;

    // XBus handler for "com.freebsdx.IME" service messages.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // The default method for fields that don't pick one (0 = Latin).
    [[nodiscard]] static uint32_t defaultLocale() noexcept;
    // Persist a new default and switch the focused field to it now.
    static void setDefaultLocale(uint32_t locale) noexcept;
    // What the focused field is using (the default when no field is focused).
    [[nodiscard]] static uint32_t currentLocale() noexcept;

    // The Hanja dictionary (data/hanja.txt), read when first needed.
    static void setDictionary(std::string path) noexcept;
    // Where a client's focused window is on the screen.
    static void setOrigin(std::function<std::pair<float, float>(const IpcSocket*)> origin) noexcept;
    // Gives that window the keyboard back: a click on the list took it to the shell.
    static void setRefocus(std::function<void()> refocus) noexcept;
    // Types `utf8` into the field of the app used before the shell (it has the keyboard:
    // its emoji window is open). False if none there takes text, or it's a password's.
    static bool typeInto(const std::string& utf8) noexcept;
    // Which app that is.
    static void setTarget(std::function<std::shared_ptr<IpcSocket>()> target) noexcept;
    // A row of the list was clicked in the shell.
    static void choose(uint32_t row) noexcept;

private:
    // Send ImePreedit (empty string → clear the preedit display).
    static void sendPreedit(const std::string& preedit) noexcept;

    // Send ImeCommit with the given UTF-8 string.
    // `replace`: bytes before the caret that it stands for.
    static void sendCommit(const std::string& utf8, std::size_t replace = 0) noexcept;

    static void askContext() noexcept;
    static void takeContext(const shared::IMEContext& c) noexcept;
    static void showChoices() noexcept;
    static void closeChoices() noexcept;
    static void commitChoice() noexcept;

    // Clear composition without sending any event.
    static void clearComposition() noexcept;
    // Commit whatever is being composed (romaji as typed, Hangul syllable).
    static void commitPending() noexcept;
    static bool filterHangul(const shared::InputMessage& msg) noexcept;
    static void broadcastMethodChanged() noexcept;
    static void toggleMethod() noexcept;

    // Try to match composition_ against the romaji table.
    // Returns true if the key was consumed (exact match committed, or prefix pending).
    static bool tryCommitRomaji() noexcept;

    // ── State ─────────────────────────────────────────────────────────────────
    // What each app's field was left with: coming back to its window (Alt+Tab), or
    // clicking in its text again, goes on in the language it was in.
    struct Field { uint32_t locale; bool on; };   // on: a field there takes text
    static std::map<std::weak_ptr<IpcSocket>, Field, std::owner_less<std::weak_ptr<IpcSocket>>> fields_;

    static std::shared_ptr<IpcSocket> active_client_;
    static uint32_t                   locale_;       // 0=off, 1=ja, 3=ko
    static std::string                composition_;  // accumulated ASCII romaji
    static hangul::Composer           hangul_;
    static hanja::List                list_;
    static uint32_t                   query_;        // the open question to the field, 0 = none
    static uint32_t                   queries_;
    static bool                       selected_;     // converting what's selected
    static float                      caret_x_, caret_y_, caret_h_;
};

// com.freebsdx.InputMethod — the input methods above as a list; SetActive
// makes one the default (and switches the focused field to it).
class InputMethodService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

} // namespace fbx::xserver
