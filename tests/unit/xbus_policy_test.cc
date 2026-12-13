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
    for (const char* s : {"com.freebsdx.Firewall", "com.freebsdx.Keychain", "com.freebsdx.Process",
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
