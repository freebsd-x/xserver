#pragma once
#include <algorithm>
#include <cstring>
#include <iterator>
#include <span>
#include <string_view>
#include "shared/protocol.h"

// Which XBus messages an untrusted client (an app) may send at all, before any
// service sees them. The dispatcher asks here first; per-operation limits
// inside an app service (appMayCall in xbus_dispatcher.cc) and runtime
// permissions (camera, microphone) come after. Kept apart from the dispatcher
// so it can be tested without the compositor.
namespace fbx::xserver::xbus_policy {

// The service name must end inside its field. strcmp on one that doesn't reads
// on into the opcode, the payload and past the message: any app could crash
// the compositor with 32 non-zero bytes.
inline bool wellFormed(const shared::XBusMessage& m) noexcept {
    return std::memchr(m.service_name_, 0, sizeof(m.service_name_)) != nullptr;
}

inline constexpr std::string_view kPrefix = "com.freebsdx.";

// Services only the shell may call: they change the system or reach the root
// broker.
inline constexpr std::string_view kShellOnly[] = {
        "AirplaneMode", "AppSandbox",
        "BatteryHealth", "ClipboardHistory", "ColorFilter", "ColorProfile", "CrashReporter",
        "DnsConfig",
        "DoNotDisturb", "Energy", "Firewall", "FocusMode",
        "GameMode", "Gesture", "KeyboardBacklight", "Keychain",
        "Keymap", "Location", "LocationServices", "Login",
        "MonoAudio", "MountedVolumes", "NetConns",
        "OptStorage", "PkgUpdates", "Pointer", "Privacy",
        "Proxy", "ReduceMotion", "RefreshRate", "SavedWifi",
        "Screens", "Screenshot", "ScrollDir", "Security", "Sessions", "Smart",
        "SysLog", "SystemSounds",
        "Thermal", "Touchpad", "Tray",
        "Usb", "UsbDevice", "VirtualKeyboard",
        "WakeLock", "WakeOnLan",
};

// Services an app may call. Everything else is the shell's alone: a service
// added to the compositor stays closed to apps until it is listed here, with
// its app-facing operations limited in appMayCall where needed. (Before, the
// default was open: KernelModules, which unloads kernel modules through the
// root broker, was callable by every app because nobody had listed it.)
inline constexpr std::string_view kAppServices[] = {
        "A11yPanel", "A11ySettings", "Accessibility", "AppManager", "AppSettings", "Audio", "Automation", "Backlight", "Bluetooth",
        "Calendar", "Camera", "Clipboard", "Clock", "Configuration", "Contacts", "Disk", "Display", "DnD", "Fetch",
        "FileChooser", "Files", "FontManager", "GPS", "Hardware", "Headless", "IME", "Idle", "Input", "LocalAi", "Locale",
        "Lock", "MIME", "MediaFolder", "MicMute", "Modem", "Sticks", "MediaPlayer", "Network", "NightLight", "Notes", "Notification", "OpenFiles", "PackageSigning", "Ping",
        "Portal", "Power", "PowerProfile", "Print", "Process", "RemoteDesktop", "Sandbox", "ScreenLock",
        "ScreenTimeout", "Screencopy", "Seat", "SecurityContext", "Session", "Sharing", "Shell", "System", "Terminal",
        "Theme", "Timezone", "Update", "VPN", "Wallpaper", "Weather", "WebData", "Window",
};

// What the Settings app may call besides, and no other app: the settings the shell's panels
// have too. (Who it is, is told by its executable: the dispatcher asks.)
inline constexpr std::string_view kForSettings[] = {
        "AppSandbox", "DefaultApps", "DoNotDisturb", "InputMethod", "KeyboardShortcuts", "Keymap", "LoginItems",
        "MountedVolumes", "Pointer", "Privacy", "ScrollDir", "Touchpad",
        // The Advanced page, and what moved from Quick Settings and the notifications panel.
        "Accounts",       // (#37: the caller's own account; adding and removing people, an administrator)
        "AdBlock", "AppTimeLimit", "AudioEq", "Backup", "BatteryHealth", "BootEnv", "ColorFilter", "ColorProfile", "CrashReporter", "CronJobs",
        "DnsConfig", "Energy", "EnvVars", "FileSync", "Firewall", "FocusMode", "GameController", "Gesture", "InputDevice", "Jails", "KeyboardBacklight",
        "KernelModules", "Keychain", "LocationServices", "MonoAudio", "NTP", "NetConns", "NetworkShare", "NotifSchedule", "NotifSound", "OptStorage",
        "PkgUpdates", "Proxy", "RefreshRate", "RemoteLogin", "SavedWifi", "Screens", "Security", "SecurityKey", "Services", "Sessions", "Smart", "SshKeys",
        "SysLog", "SystemSounds", "TextReplacement", "Thermal", "Totp", "UsbDevice", "WakeOnLan",
};

inline std::string_view shortName(std::string_view service) noexcept {
    return service.starts_with(kPrefix) ? service.substr(kPrefix.size()) : std::string_view{};
}

inline bool shellOnly(std::string_view service) noexcept {
    const auto n = shortName(service);
    return !n.empty() && std::find(std::begin(kShellOnly), std::end(kShellOnly), n) != std::end(kShellOnly);
}

inline bool appService(std::string_view service) noexcept {
    const auto n = shortName(service);
    return !n.empty() && std::find(std::begin(kAppServices), std::end(kAppServices), n) != std::end(kAppServices);
}

// May an untrusted client address this service at all? (Call only on a
// wellFormed message.)
inline bool appMayAddress(std::string_view service) noexcept {
    return appService(service) && !shellOnly(service);
}

// May Settings send this, where other apps may not? (Call only on a wellFormed message.)
inline bool settingsMayCall(const shared::XBusMessage& m) noexcept {
    const auto n = shortName(m.service_name_);
    if (n.empty() || std::find(std::begin(kForSettings), std::end(kForSettings), n) == std::end(kForSettings)) return false;
    if (n == "InputMethod")      // (a Hanja or an emoji chosen is the shell's to type)
        return m.opcode_ != static_cast<uint32_t>(shared::ImOpcode::Choose) && m.opcode_ != static_cast<uint32_t>(shared::ImOpcode::Type);
    if (n == "Keychain")         // (what's saved and for whom, never a password itself)
        return m.opcode_ != static_cast<uint32_t>(shared::KeychainOpcode::Retrieve) && m.opcode_ != static_cast<uint32_t>(shared::KeychainOpcode::Store);
    if (n == "AppSandbox" && m.opcode_ == static_cast<uint32_t>(shared::AppSandboxOpcode::SetPermission)) {
        shared::AppSandboxPermRequest r{};      // what it shows: the network, camera, microphone, screen
        std::memcpy(&r, m.payload_, sizeof(r));
        return r.permission_ <= 2 || r.permission_ == 5;
    }
    return true;
}

// What the Welcome app (#41) may send besides, and no other app: what its pages set, the
// way Settings does, and nothing more. Its own account only (never adding, removing or a
// password); of the settings, the ones it shows. (Who it is: its executable, asked by the
// dispatcher.)
inline constexpr std::string_view kWelcomeSettings[] = {
        "welcome.done", "taskbar.weather", "shell.pinned", "shell.pinned.1", "shell.pinned.2", "shell.pinned.3",
        "shell.pinned.4", "shell.tiles",
};
inline bool welcomeMayCall(const shared::XBusMessage& m) noexcept {
    using namespace shared;
    const auto n = shortName(m.service_name_);
    const uint32_t op = m.opcode_;
    auto is = [op](auto o) { return op == static_cast<uint32_t>(o); };
    if (n == "Accounts")         return is(AccountsOpcode::Me) || is(AccountsOpcode::SetName) || is(AccountsOpcode::SetPicture);
    if (n == "Keymap")           return is(KeymapOpcode::GetLayout) || is(KeymapOpcode::SetLayout);
    if (n == "LocationServices") return is(LocationOpcode::GetState) || is(LocationOpcode::SetEnabled);
    if (n == "Privacy")          return is(PrivacyOpcode::GetStatus) || is(PrivacyOpcode::SetCameraBlocked) || is(PrivacyOpcode::SetMicBlocked);
    if (n == "Network")          return is(NetworkOpcode::GetStatus) || is(NetworkOpcode::Scan) || is(NetworkOpcode::Connect);
    if (n == "Wallpaper")        return is(WallpaperOpcode::GetWallpaper) || is(WallpaperOpcode::SetWallpaper);
    if (n == "Configuration") {
        if (op == 0x01) return true;                                    // GetValue
        if (op != 0x02) return false;                                   // SetValue: its own few
        ConfigValue kv{};
        std::memcpy(&kv, m.payload_, sizeof(kv));
        const std::string_view key(kv.key_, ::strnlen(kv.key_, sizeof(kv.key_)));
        return std::find(std::begin(kWelcomeSettings), std::end(kWelcomeSettings), key) != std::end(kWelcomeSettings);
    }
    return false;
}

// What the live stick's installer may send besides, and no other app: the installing
// itself, and the keyboard's layout (the password is typed on it).
inline bool installerMayCall(const shared::XBusMessage& m) noexcept {
    const auto n = shortName(m.service_name_);
    if (n == "Install") return true;
    return n == "Keymap" && (m.opcode_ == static_cast<uint32_t>(shared::KeymapOpcode::GetLayout) ||
                             m.opcode_ == static_cast<uint32_t>(shared::KeymapOpcode::SetLayout));
}

// The Wayland bridge: how the keyboard is set, for its programs' (asked, never changed).
inline bool bridgeMayCall(const shared::XBusMessage& m) noexcept {
    return shortName(m.service_name_) == "Keymap" && (m.opcode_ == static_cast<uint32_t>(shared::KeymapOpcode::GetLayout) ||
                                                      m.opcode_ == static_cast<uint32_t>(shared::KeymapOpcode::GetRepeat));
}

// Recovery's app, and no other: mending the installed system.
inline bool recoveryMayCall(const shared::XBusMessage& m) noexcept { return shortName(m.service_name_) == "Recovery"; }

}  // namespace fbx::xserver::xbus_policy
