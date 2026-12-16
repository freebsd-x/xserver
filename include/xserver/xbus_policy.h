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
        "AirplaneMode", "AppSandbox", "AudioOutput", "AutoBrightness", "BatteryDrain",
        "BatteryHealth", "ClipboardHistory", "ColorFilter", "ColorProfile", "CrashReporter", "CursorSize",
        "DNS", "DataSaver", "DiskUsage", "DisplayArrange", "DisplayScale", "DnsConfig",
        "DoNotDisturb", "Dock", "Energy", "Firewall", "FocusMode", "FramePerf",
        "GameMode", "Gesture", "GpuMonitor", "GpuStats", "KeyboardBacklight", "Keychain",
        "Keymap", "License", "Location", "LocationServices", "Login", "MemPressure",
        "MicMute", "MonoAudio", "MountedVolumes", "NetConns", "Netstat", "NightShift",
        "OptStorage", "Packages", "PkgUpdates", "Pointer", "Privacy",
        "Proxy", "ReduceMotion", "RefreshRate", "RotationLock", "SavedWifi",
        "Screenshot", "ScrollDir", "Security", "Sessions", "Smart",
        "SpatialAudio", "StageManager", "Stylus", "SysInfo", "SysLog", "SystemSounds",
        "TextSize", "Thermal", "Timezone", "Touchpad", "Tray", "TrueTone",
        "TrustedDevices", "UpdateChannel", "Usb", "UsbDevice", "UsbDevices", "VirtualKeyboard",
        "WakeLock", "WakeOnLan",
};

// Services an app may call. Everything else is the shell's alone: a service
// added to the compositor stays closed to apps until it is listed here, with
// its app-facing operations limited in appMayCall where needed. (Before, the
// default was open: KernelModules, which unloads kernel modules through the
// root broker, was callable by every app because nobody had listed it.)
inline constexpr std::string_view kAppServices[] = {
        "A11yPanel", "A11ySettings", "Accessibility", "AppManager", "AppSettings", "Archive", "Audio", "Automation", "Backlight", "Bluetooth",
        "Calendar", "Camera", "Clipboard", "Configuration", "Contacts", "Disk", "Display", "DnD", "Fetch",
        "FileChooser", "Files", "FontManager", "GPS", "Hardware", "Headless", "IME", "Idle", "Input", "Locale",
        "Lock", "MIME", "MediaFolder", "MediaPlayer", "Network", "NightLight", "Notes", "Notification", "PackageSigning", "Ping",
        "Portal", "Power", "PowerProfile", "Print", "Process", "RemoteDesktop", "Sandbox", "ScreenLock",
        "ScreenTimeout", "Screencopy", "Seat", "SecurityContext", "Session", "Shell", "System", "Terminal",
        "Theme", "Update", "VPN", "Wallpaper", "Weather", "Window", "XWayland",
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

}  // namespace fbx::xserver::xbus_policy
