#include "xserver/app_settings.h"
#include "xserver/desktop_services.h"
#include "xserver/ipc_socket.h"
#include "xserver/safe_store.h"
#include "shared/logger.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>
#include <sys/stat.h>

namespace fbx::xserver {

namespace {

bool plain(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

template <size_t N>
std::string text(const char (&field)[N]) { return {field, ::strnlen(field, N)}; }

}  // namespace

bool AppSettingsStore::goodApp(std::string_view app) noexcept {
    return !app.empty() && app.size() < 64 && app[0] != '.' && std::all_of(app.begin(), app.end(), [](char c) {
        return plain(c) || (c >= 'A' && c <= 'Z');
    });
}

bool AppSettingsStore::goodName(std::string_view name) noexcept {
    return !name.empty() && name.size() < 32 && std::all_of(name.begin(), name.end(), plain);
}

bool AppSettingsStore::goodValue(std::string_view value) noexcept {
    return value.size() < sizeof(shared::AppSetting::value_) &&
           std::none_of(value.begin(), value.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
}

AppSettingsStore::Values& AppSettingsStore::load(const std::string& app) {
    if (const auto it = loaded_.find(app); it != loaded_.end()) return it->second;
    Values& values = loaded_[app];
    std::ifstream in(file(app));
    std::string line;
    while (values.size() <= shared::kMaxAppSettings && std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string name = line.substr(0, eq), value = line.substr(eq + 1);
        const bool ours = name.starts_with('@') && goodName(std::string_view(name).substr(1));
        if ((ours || goodName(name)) && goodValue(value)) values[std::move(name)] = std::move(value);
    }
    return values;
}

void AppSettingsStore::save(const std::string& app, const Values& values) {
    if (values.empty()) return safestore::remove(file(app));
    if (!made_->exchange(true)) {
        std::error_code ec;
        std::filesystem::create_directories(dir_, ec);
        (void)::chmod(dir_.c_str(), 0700);
    }
    // Not here: every window closed saves where it was, and with the disk busy the whole desktop
    // stood still for it (up to 143 ms, seen 2026-12-29).
    std::string text;
    for (const auto& [name, value] : values) text += name + '=' + value + '\n';
    safestore::write(file(app), std::move(text), [made = made_](bool ok) { if (!ok) *made = false; });   // (its folder went, maybe)
}

std::optional<std::string> AppSettingsStore::get(const std::string& app, const std::string& name) {
    if (!goodApp(app)) return std::nullopt;
    const Values& values = load(app);
    const auto it = values.find(name);
    return it == values.end() ? std::nullopt : std::optional(it->second);
}

bool AppSettingsStore::set(const std::string& app, const std::string& name, const std::string& value) {
    const bool ours = name.starts_with('@');
    if (!goodApp(app) || gone_.contains(app) || !goodName(ours ? std::string_view(name).substr(1) : std::string_view(name)) || !goodValue(value)) return false;
    Values& values = load(app);
    const auto it = values.find(name);
    if (value.empty() ? it == values.end() : it != values.end() && it->second == value) return true;   // as it is
    if (it == values.end() && !ours && values.size() >= shared::kMaxAppSettings) return false;
    if (value.empty()) values.erase(it);
    else values[name] = value;
    save(app, values);
    return true;
}

void AppSettingsStore::forget(const std::string& app) {
    if (!goodApp(app)) return;
    loaded_.erase(app);
    gone_.insert(app);
    safestore::remove(file(app));
}

uint32_t AppSettingsStore::reset() {
    loaded_.clear();
    (void)safestore::flush(3000);                        // (what's still to be written would be there after)
    uint32_t apps = 0;
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (std::filesystem::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) files.push_back(it->path());
    for (const auto& f : files) {
        if (!goodApp(f.filename().string())) continue;   // (nothing of ours)
        std::error_code gone;
        if (std::filesystem::is_regular_file(f, gone) && std::filesystem::remove(f, gone)) ++apps;
    }
    return apps;
}

AppSettingsStore& AppSettingsService::store() {
    static AppSettingsStore s([] {
        const char* home = std::getenv("HOME");
        return (home && *home ? std::string(home) + "/.config/freebsd-x" : std::string("/tmp/freebsd-x-config.d")) + "/app-settings";
    }());
    return s;
}

static std::function<void()> g_on_reset;
void AppSettingsService::setOnReset(std::function<void()> cb) noexcept { g_on_reset = std::move(cb); }

// Found out once for a connection and kept: an app's last changes come as it ends, and
// once it has ended the kernel no longer says what it ran.
std::string AppSettingsService::appOf(const std::shared_ptr<IpcSocket>& client) noexcept {
    if (!client) return {};
    if (client->settingsApp().empty())
        if (std::string id = verifiedAppId(client->fd()); AppSettingsStore::goodApp(id)) {
            store().back(id);
            client->setSettingsApp(id);
        }
    return client->settingsApp();
}

void AppSettingsService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AppSettingsOpcode;
    if (!client) return;
    shared::XBusMessage out{};
    out.transaction_id_ = msg.transaction_id_;
    out.opcode_ = msg.opcode_;
    std::strncpy(out.service_name_, "com.freebsdx.AppSettings", sizeof(out.service_name_) - 1);

    if (static_cast<O>(msg.opcode_) == O::ResetAll) {   // (who may: appMayCall)
        const uint32_t apps = store().reset();
        if (g_on_reset) g_on_reset();
        LOG_INFO("AppSettings: reset, {} apps had any", apps);
        std::memcpy(out.payload_, &apps, sizeof(apps));
    } else {
        shared::AppSetting req{}, rep{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const bool shown = static_cast<O>(msg.opcode_) == O::Shown;      // (the shell's: it's no app)
        const std::string app = shown ? std::string() : appOf(client), name = text(req.name_), value = text(req.value_);
        std::memcpy(rep.name_, name.data(), std::min(name.size(), sizeof(rep.name_) - 1));
        if (shown) {        // the shell's widgets board (#40)
            const bool listed = std::any_of(std::begin(shared::kShownToShell), std::end(shared::kShownToShell),
                                            [&](const char* s) { return name == s; });
            if (client->isTrusted() && listed) {
                const size_t slash = name.find('/');
                if (const auto found = store().get(name.substr(0, slash), name.substr(slash + 1))) {
                    rep.found_ = 1;
                    std::memcpy(rep.value_, found->data(), std::min(found->size(), sizeof(rep.value_) - 1));
                }
            }
        } else if (!app.empty() && AppSettingsStore::goodName(name)) {   // ('@' ones are no app's)
            if (static_cast<O>(msg.opcode_) == O::Set) {
                rep.found_ = store().set(app, name, value) ? 1 : 0;
            } else if (static_cast<O>(msg.opcode_) == O::Get) {
                if (const auto found = store().get(app, name)) {
                    rep.found_ = 1;
                    std::memcpy(rep.value_, found->data(), std::min(found->size(), sizeof(rep.value_) - 1));
                }
            }
        }
        std::memcpy(out.payload_, &rep, sizeof(rep));
    }
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
}

}  // namespace fbx::xserver
