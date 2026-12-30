#pragma once

#include "shared/protocol.h"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace fbx::xserver {

class IpcSocket;

// The store: a small file for each app in <dir>, by the app's identifier.
// Names an app can't use (they start with '@') are the compositor's own: where the
// app's window was. Event loop only.
class AppSettingsStore {
public:
    explicit AppSettingsStore(std::string dir) : dir_(std::move(dir)) {}

    [[nodiscard]] std::optional<std::string> get(const std::string& app, const std::string& name);
    // An empty value removes it. False if it isn't kept: a bad name or value, too many.
    bool set(const std::string& app, const std::string& name, const std::string& value);
    // The app is removed: nothing more is kept for one still running, until it's
    // installed and started again (back()).
    void forget(const std::string& app);
    void back(const std::string& app) { gone_.erase(app); }
    // Its file, and how big it is (Settings > Apps).
    [[nodiscard]] std::string fileOf(const std::string& app) const { return goodApp(app) ? file(app) : std::string(); }
    // Every app's; how many had any.
    uint32_t reset();

    // An identifier that can be a file's name: a user's bundle picks its own.
    [[nodiscard]] static bool goodApp(std::string_view app) noexcept;
    [[nodiscard]] static bool goodName(std::string_view name) noexcept;    // an app's
    [[nodiscard]] static bool goodValue(std::string_view value) noexcept;

private:
    using Values = std::map<std::string, std::string>;
    Values& load(const std::string& app);
    void save(const std::string& app, const Values& values);   // (on the disk a little later: safe_store.h)
    [[nodiscard]] std::string file(const std::string& app) const { return dir_ + "/" + app; }

    std::string dir_;
    std::map<std::string, Values> loaded_;
    std::set<std::string> gone_;
    std::shared_ptr<std::atomic<bool>> made_ = std::make_shared<std::atomic<bool>>(false);   // its folder
};

// com.freebsdx.AppSettings (protocol/app_settings.h).
class AppSettingsService {
public:
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
    static void setOnReset(std::function<void()> cb) noexcept;
    static AppSettingsStore& store();   // ~/.config/freebsd-x/app-settings

    // The app a window belongs to, for its place: "" if it's none of the installed ones.
    static std::string appOf(const std::shared_ptr<IpcSocket>& client) noexcept;

    inline static const std::string kWindow = "@window";
};

}  // namespace fbx::xserver
