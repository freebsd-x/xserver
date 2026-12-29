#pragma once

#include "shared/protocol.h"

#include <atomic>
#include <cstdint>
#include <string_view>

// The desktop's global keyboard shortcuts, as handled by InputManager and the
// compositor's key path. com.freebsdx.KeyboardShortcuts lists them and can
// switch any off; each handler checks enabled() so a disabled shortcut's keys
// go to the focused app instead. (Ctrl+Alt+Esc force quit, Ctrl+Alt+Del and the media/
// brightness keys aren't listed and can't be disabled.)
namespace fbx::xserver::shortcuts {

enum Id : uint32_t {
    kSearch, kDashboard, kClipboard, kColorPicker, kQuickNote, kHelp, kScreenshot,
    kLock, kClose, kTerminal, kSwitchWindows, kWorkspaces, kSnap, kTiling, kDebugOverlay,
    kLauncher,   // (new ones last: which are off is kept as bits)
    kEmoji, kSnapLayouts, kWidgets, kAssistant, kDesktop, kFiles, kSettings,
    kCount
};

struct Def {
    Id          id;
    const char* action;    // ≤ 47 chars (KeyShortcutPage::action_)
    const char* binding;   // ≤ 15 chars (KeyShortcutPage::binding_)
};

inline constexpr Def kAll[kCount] = {
    {kSearch,        "Search",                         "Super+Space"},
    {kDashboard,     "Dashboard",                      "Super+C"},
    {kClipboard,     "Clipboard history",              "Super+V"},
    {kColorPicker,   "Color picker",                   "Super+P"},
    {kQuickNote,     "Quick note",                     "Super+N"},
    {kHelp,          "Shortcut help",                  "Super+/"},
    {kScreenshot,    "Screenshot (Shift: region)",     "PrtSc"},
    {kLock,          "Lock screen",                    "Super+L"},
    {kClose,         "Close window",                   "Super+Q"},
    {kTerminal,      "Open terminal",                  "Super+Enter"},
    {kSwitchWindows, "Switch windows",                 "Alt+Tab"},
    {kWorkspaces,    "Workspaces (Shift: move window)", "Super+1..9"},
    {kSnap,          "Snap / maximize / move window",  "Super+Arrows"},
    {kTiling,        "Tiling (layout, resize, focus)", "Super+A/[/]/M"},
    {kDebugOverlay,  "GPU frame-time overlay",         "Super+F3"},
    {kLauncher,      "App launcher",                   "Super"},
    {kEmoji,         "Emoji and symbols",              "Super+."},
    {kSnapLayouts,   "Snap layouts",                   "Super+Z"},
    {kWidgets,       "Widgets",                        "Super+W"},
    {kAssistant,     "Assistant, listening",           "Super+H"},
    {kDesktop,       "Show the desktop",               "Super+D"},
    {kFiles,         "Open Files",                     "Super+F"},
    {kSettings,      "Open Settings",                  "Super+S"},
};

// Bit i set = shortcut i disabled. Written by KeyboardShortcutsService, read
// on the input path.
inline std::atomic<uint32_t> g_disabled{0};

inline bool enabled(Id id) { return (g_disabled.load(std::memory_order_relaxed) & (1u << id)) == 0; }

inline void setEnabled(Id id, bool on) {
    if (on) g_disabled.fetch_and(~(1u << id));
    else    g_disabled.fetch_or(1u << id);
}

// What a key pressed with these modifiers (Shift 1, Ctrl 2, Alt 4, Super 8) means to the
// desktop. The one place that says so: a combination has one meaning, or none (id kCount).
// `type`: what the compositor is told; KeyPress: it acts on the key itself.
struct Meaning {
    Id                     id = kCount;
    shared::InputEventType type = shared::InputEventType::KeyPress;
    int32_t                a = 0, b = 0;
    explicit operator bool() const noexcept { return id != kCount; }
};

inline Meaning meaningOf(uint32_t key, uint32_t mods) noexcept {
    using T = shared::InputEventType;
    const bool shift = mods & 1u;
    const auto on = [](Meaning m) { return enabled(m.id) ? m : Meaning{}; };
    if (key == 15 && (mods & 4u)) return on({kSwitchWindows, T::CycleFocus, 0, shift ? -1 : 1});            // Alt+Tab
    if (key == 99) return on({kScreenshot, shift ? T::ScreenshotCaptureRegion : T::ScreenshotCapture});     // PrtSc
    if (!(mods & 8u)) return {};
    if (key >= 2 && key <= 10) return on(shift ? Meaning{kWorkspaces, T::WorkspaceSwitch, -6, static_cast<int32_t>(key) - 2}
                                                   : Meaning{kWorkspaces, T::WorkspaceSwitch, static_cast<int32_t>(key) - 2});   // 1..9
    switch (key) {
    case 57: return on({kSearch, T::SearchToggle});                    // Space
    case 46: return on({kDashboard, T::DashboardToggle});              // C
    case 47: return on({kClipboard, T::ClipboardHistoryToggle});       // V
    case 25: return on({kColorPicker, T::ColorPickerToggle});          // P
    case 49: return on({kQuickNote, T::QuickNoteToggle});              // N
    case 53: return on({kHelp, T::ShortcutHelpToggle});                // /
    case 52: return on({kEmoji, T::EmojiToggle});                      // .
    case 17: return on({kWidgets, T::WidgetsToggle});                  // W
    case 44: return on({kSnapLayouts, T::SnapLayoutsToggle});          // Z
    case 61: return on({kDebugOverlay, T::DebugOverlayToggle});        // F3
    case 28: return on({kTerminal});                                   // Enter
    case 16: return on({kClose});                                      // Q
    case 32: return on({kDesktop});                                    // D
    case 33: return on({kFiles, T::OpenApp, 0});                       // F
    case 31: return on({kSettings, T::OpenApp, 1});                    // S
    // Shift with H, J, K, L: to the window left, below, above, right.
    case 35: return on(shift ? Meaning{kTiling, T::WorkspaceSwitch, -4, 0} : Meaning{kAssistant});
    case 36: return shift ? on({kTiling, T::WorkspaceSwitch, -4, 3}) : Meaning{};
    case 37: return shift ? on({kTiling, T::WorkspaceSwitch, -4, 2}) : Meaning{};
    case 38: return on(shift ? Meaning{kTiling, T::WorkspaceSwitch, -4, 1} : Meaning{kLock});
    case 30: return on({kTiling, T::WorkspaceSwitch, -2});             // A: the next layout
    case 50: return on({kTiling, T::WorkspaceSwitch, -5});             // M: to the main place
    case 26: case 27: return shift ? Meaning{} : on({kTiling, T::WorkspaceSwitch, -3, key == 27 ? 1 : -1});   // [ ]
    case 103: return on({kSnap, T::SnapWindow, shift ? 7 : 0});        // Up: whole (Shift: bottom right)
    case 108: return on({kSnap, T::SnapWindow, shift ? 6 : 2});        // Down: as it was (Shift: bottom left)
    case 105: case 106: {                                              // Left, Right
        const int32_t to = key == 105 ? -1 : 1;
        if (shift) return on({kSnap, T::MoveWindowToOutput, 0, to});   // the next screen; with one, a corner
        return on({kSnap, T::SnapWindow, to < 0 ? 1 : 3});
    }
    default: return {};
    }
}

// The shortcut with this action name, or kCount.
inline Id byAction(std::string_view action) {
    for (const auto& d : kAll) if (action == d.action) return d.id;
    return kCount;
}

}  // namespace fbx::xserver::shortcuts
