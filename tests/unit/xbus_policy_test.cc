// Which XBus messages an app may send at all (include/xserver/xbus_policy.h).
#include <gtest/gtest.h>
#include <cstring>
#include <set>
#include <string>
#include "xserver/xbus_policy.h"

using namespace fbx::xserver;
namespace shared = fbx::shared;

static shared::XBusMessage named(const char* name) {
    shared::XBusMessage m{};
    std::strncpy(m.service_name_, name, sizeof(m.service_name_) - 1);
    return m;
}

TEST(XBusPolicy, NameMustEndInsideItsField) {
    auto m = named("com.freebsdx.Ping");
    EXPECT_TRUE(xbus_policy::wellFormed(m));
    std::memset(m.service_name_, 'A', sizeof(m.service_name_));   // no NUL anywhere
    std::memset(m.payload_, 'B', sizeof(m.payload_));
    EXPECT_FALSE(xbus_policy::wellFormed(m));
    m.service_name_[sizeof(m.service_name_) - 1] = '\0';         // ends on the last byte
    EXPECT_TRUE(xbus_policy::wellFormed(m));
}

TEST(XBusPolicy, AppServicesAreOpen) {
    for (const char* s : {"com.freebsdx.Clipboard", "com.freebsdx.Notification", "com.freebsdx.FileChooser",
                          "com.freebsdx.Fetch", "com.freebsdx.Window"})
        EXPECT_TRUE(xbus_policy::appMayAddress(s)) << s;
}

TEST(XBusPolicy, UnlistedServicesAreClosed) {
    // A service nobody listed for apps: closed by default.
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.SomethingNew"));
    // Unloads kernel modules through the root broker; was open to every app.
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.KernelModules"));
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.Storage"));
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.LoginItems"));
}

TEST(XBusPolicy, ShellOnlyServicesAreClosed) {
    for (const char* s : {"com.freebsdx.Firewall", "com.freebsdx.Keychain", "com.freebsdx.NetConns",
                          "com.freebsdx.Tray", "com.freebsdx.AppSandbox"}) {
        EXPECT_TRUE(xbus_policy::shellOnly(s)) << s;
        EXPECT_FALSE(xbus_policy::appMayAddress(s)) << s;
    }
}

TEST(XBusPolicy, NameNeedsThePrefixAndAnExactMatch) {
    EXPECT_FALSE(xbus_policy::appMayAddress("Clipboard"));
    EXPECT_FALSE(xbus_policy::appMayAddress("org.other.Clipboard"));
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.Clipboar"));
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx.ClipboardX"));
    EXPECT_FALSE(xbus_policy::appMayAddress("com.freebsdx."));
    EXPECT_FALSE(xbus_policy::appMayAddress(""));
}

TEST(XBusPolicy, SettingsMayDoMoreThanOtherAppsButNotAll) {
    for (auto n : xbus_policy::kForSettings) {
        const std::string s = std::string(xbus_policy::kPrefix) + std::string(n);
        EXPECT_LT(s.size(), sizeof(shared::XBusMessage::service_name_)) << s;
        EXPECT_FALSE(xbus_policy::appMayAddress(s)) << s;             // no other app
        EXPECT_TRUE(xbus_policy::settingsMayCall(named(s.c_str()))) << s;
    }
    for (const char* s : {"com.freebsdx.VirtualMachines", "com.freebsdx.Screenshot", "com.freebsdx.ClipboardHistory", "com.freebsdx.Login", "Pointer", ""})
        EXPECT_FALSE(xbus_policy::settingsMayCall(named(s))) << s;
    auto m = named("com.freebsdx.InputMethod");
    m.opcode_ = static_cast<uint32_t>(shared::ImOpcode::Choose);
    EXPECT_FALSE(xbus_policy::settingsMayCall(m));
    m.opcode_ = static_cast<uint32_t>(shared::ImOpcode::Type);
    EXPECT_FALSE(xbus_policy::settingsMayCall(m));
    m = named("com.freebsdx.Keychain");                            // never a password
    for (auto op : {shared::KeychainOpcode::Retrieve, shared::KeychainOpcode::Store}) {
        m.opcode_ = static_cast<uint32_t>(op);
        EXPECT_FALSE(xbus_policy::settingsMayCall(m));
    }
    m = named("com.freebsdx.AppSandbox");
    m.opcode_ = static_cast<uint32_t>(shared::AppSandboxOpcode::SetPermission);
    for (uint32_t cap = 0; cap < 8; ++cap) {
        shared::AppSandboxPermRequest r{};
        r.permission_ = cap;
        std::memcpy(m.payload_, &r, sizeof(r));
        EXPECT_EQ(xbus_policy::settingsMayCall(m), cap <= 2 || cap == 5) << cap;
    }
}

// The live stick's installer: its own service and the keyboard's layout. No other way in to
// the first, Settings and Welcome included.
TEST(XBusPolicy, OnlyTheInstallerInstalls) {
    auto m = named("com.freebsdx.Install");
    EXPECT_TRUE(xbus_policy::installerMayCall(m));
    EXPECT_FALSE(xbus_policy::settingsMayCall(m));
    EXPECT_FALSE(xbus_policy::welcomeMayCall(m));
    EXPECT_FALSE(xbus_policy::appMayAddress(m.service_name_));
    m = named("com.freebsdx.Keymap");
    m.opcode_ = static_cast<uint32_t>(shared::KeymapOpcode::SetLayout);
    EXPECT_TRUE(xbus_policy::installerMayCall(m));
    for (const char* n : {"com.freebsdx.Accounts", "com.freebsdx.Power", "com.freebsdx.Keychain", "com.freebsdx.InstallX"})
        EXPECT_FALSE(xbus_policy::installerMayCall(named(n))) << n;
}

TEST(XBusPolicy, OnlyRecoveryRecovers) {
    const auto m = named("com.freebsdx.Recovery");
    EXPECT_TRUE(xbus_policy::recoveryMayCall(m));
    EXPECT_FALSE(xbus_policy::installerMayCall(m));
    EXPECT_FALSE(xbus_policy::settingsMayCall(m));
    EXPECT_FALSE(xbus_policy::welcomeMayCall(m));
    EXPECT_FALSE(xbus_policy::appMayAddress(m.service_name_));
    for (const char* n : {"com.freebsdx.Install", "com.freebsdx.Accounts", "com.freebsdx.Power"})
        EXPECT_FALSE(xbus_policy::recoveryMayCall(named(n))) << n;
}

TEST(XBusPolicy, NoServiceIsBothAppAndShellOnly) {
    std::set<std::string_view> shell(std::begin(xbus_policy::kShellOnly), std::end(xbus_policy::kShellOnly));
    for (auto n : xbus_policy::kAppServices) EXPECT_FALSE(shell.count(n)) << n;
}

TEST(XBusPolicy, EveryNameFitsTheWireField) {
    // "com.freebsdx." + name and its NUL must fit the 32-byte field, or no
    // client could ever address it.
    for (auto n : xbus_policy::kAppServices)
        EXPECT_LT(xbus_policy::kPrefix.size() + n.size(), sizeof(shared::XBusMessage::service_name_)) << n;
    for (auto n : xbus_policy::kShellOnly)
        EXPECT_LT(xbus_policy::kPrefix.size() + n.size(), sizeof(shared::XBusMessage::service_name_)) << n;
}
