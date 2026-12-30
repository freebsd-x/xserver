#include "xserver/at_work.h"
#include "xserver/aside.h"
#include "shared/letter_case.h"
#include "xserver/wire_string.h"
#include "shared/app_data.h"
#include "xserver/fs_noexcept.h"
#include "xserver/mini_json.h"
#include <mutex>
#include "xserver/fetch_broker.h"
#include "xserver/app_manager_service.h"
#include "xserver/data_helper.h"
#include "xserver/app_settings.h"
#include "xserver/bundle_install.h"
#include "xserver/async_shell.h"
#include "xserver/ipc_socket.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/mime_service.h"
#include "xserver/login_items_service.h"
#include "xserver/pkg_signing_service.h"
#include "xserver/shell_util.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/desktop_services.h"
#include "xserver/safe_store.h"
#include "shared/event_log.h"
#include "shared/personal_data.h"
#include <sys/stat.h>
#include <array>
#include <csignal>
#include <utility>
#include <map>
#include <sys/wait.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <algorithm>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
namespace fbx::xserver {

// ─── Catalog statics ──────────────────────────────────────────────────────────

static constexpr const char* kCatalogUrl       = "https://pkg.freebsd-x.org/catalog.json";

struct CatalogEntry {
    std::string identifier;
    std::string name;
    std::string version;
    std::string category;
    std::string description;
    std::string download_url;
    uint32_t    size_kb{0};
};

// (A thread of its own fetches a new one, while the event loop answers from it.)
static std::mutex                g_catalog_mutex;
static std::vector<CatalogEntry> g_catalog;

// JSON scanning of manifests / the catalog: xserver/mini_json.h.

// (g_catalog_mutex held.)
static void loadCatalogFromDisk() {
    const fs::path cache = fbx::shared::appdata::cache(fbx::shared::appdata::kDesktop, "catalog.json");
    if (!fsn::exists(cache)) return;

    std::ifstream f(cache);
    if (!f) return;
    std::string json{std::istreambuf_iterator<char>(f), {}};

    g_catalog.clear();
    auto entries = mini_json::objectArray(json, "packages");
    for (const auto& e : entries) {
        CatalogEntry ce;
        auto get = [&](const char* k) -> std::string {
            auto it = e.find(k); return it != e.end() ? it->second : "";
        };
        ce.identifier   = get("identifier");
        ce.name         = get("name");
        ce.version      = get("version");
        ce.category     = get("category");
        ce.description  = get("description");
        ce.download_url = get("download_url");
        std::string skb = get("size_kb");
        // Catalog is a downloaded file → treat size_kb as untrusted: stoul throws
        // on non-numeric input, which would abort the whole catalog parse.
        try { ce.size_kb = skb.empty() ? 0u : static_cast<uint32_t>(std::stoul(skb)); }
        catch (...) { ce.size_kb = 0u; }
        if (!ce.identifier.empty() && !ce.name.empty())
            g_catalog.push_back(std::move(ce));
    }
}

static shared::AppManagerRemotePage buildRemotePage(
        const std::vector<CatalogEntry>& entries, uint32_t page) noexcept {
    shared::AppManagerRemotePage pg{};
    pg.total_    = static_cast<uint32_t>(entries.size());
    pg.page_     = page;
    pg.has_more_ = 0;
    pg.valid_    = 0;

    if (page < entries.size()) {
        const auto& e = entries[page];
        pg.valid_    = 1;
        pg.has_more_ = (page + 1 < entries.size()) ? 1 : 0;
        std::strncpy(pg.identifier_, e.identifier.c_str(), sizeof(pg.identifier_)-1);
        std::strncpy(pg.name_,       e.name.c_str(),       sizeof(pg.name_)-1);
        std::strncpy(pg.version_,    e.version.c_str(),    sizeof(pg.version_)-1);
        std::strncpy(pg.category_,   e.category.c_str(),   sizeof(pg.category_)-1);
        std::strncpy(pg.description_,e.description.c_str(),sizeof(pg.description_)-1);
        pg.size_kb_  = e.size_kb;
        pg.installed_ = 0; // AppManager UI can cross-reference with local list
    }
    return pg;
}

static void BroadcastInstallProgress(const std::string& id, uint32_t pct,
                                      uint32_t status, const std::string& msg_str) noexcept {
    shared::AppInstallProgress prog{};
    std::strncpy(prog.identifier_, id.c_str(), sizeof(prog.identifier_)-1);
    prog.percent_ = pct;
    prog.status_  = status;
    std::strncpy(prog.message_, msg_str.c_str(), sizeof(prog.message_)-1);
    shared::XBusMessage bmsg{};
    std::strncpy(bmsg.service_name_, "com.freebsdx.AppManager", sizeof(bmsg.service_name_)-1);
    bmsg.opcode_ = static_cast<uint32_t>(shared::AppManagerOpcode::InstallProgress);
    std::memcpy(bmsg.payload_, &prog, sizeof(prog));
    BroadcastXBusMessage(bmsg);
}

// ─── Helpers ─────────────────────────────────────────────────────────────────

struct BundleMeta {
    std::string name;
    std::string version;
    std::string identifier;
    std::string executable;
    std::string icon;
    std::vector<std::string> mime_types;
    bool valid{false};
};

static BundleMeta metaOf(const std::string& content) noexcept {
    BundleMeta m;
    m.name       = mini_json::value(content, "name");
    m.version    = mini_json::value(content, "version");
    m.identifier = mini_json::value(content, "identifier");
    m.executable = mini_json::value(content, "executable");
    m.icon       = mini_json::value(content, "icon");
    m.mime_types = mini_json::array(content, "mime_types");
    m.valid      = !m.name.empty() && !m.identifier.empty();
    return m;
}

static BundleMeta readManifest(const fs::path& bundle_dir) noexcept {
    std::ifstream f(bundle_dir / "manifest.json");
    if (!f) return {};
    return metaOf(std::string((std::istreambuf_iterator<char>(f)), {}));
}

static std::string idIn(const fs::path& bundle_dir) { return readManifest(bundle_dir).identifier; }

static shared::AppInfo makeAppInfo(const fs::path& bundle_dir,
                                   const BundleMeta& m) noexcept {
    shared::AppInfo info{};
    std::strncpy(info.identifier_, m.identifier.c_str(), sizeof(info.identifier_) - 1);
    std::strncpy(info.name_,       m.name.c_str(),       sizeof(info.name_)       - 1);
    std::strncpy(info.version_,    m.version.c_str(),    sizeof(info.version_)    - 1);

    // Resolve icon path: prefer SVG, fall back to manifest value
    fs::path svg = bundle_dir / "Resources/icon.svg";
    fs::path png = bundle_dir / (m.icon.empty() ? "Resources/icon.png" : m.icon);
    std::string icon_path = fsn::exists(svg) ? svg.string() : png.string();
    std::strncpy(info.icon_path_, icon_path.c_str(), sizeof(info.icon_path_) - 1);
    info.installed_ = 1;
    return info;
}

// ─── What each app keeps (shared/app_data.h) ──────────────────────────────────

namespace {

std::map<std::string, std::vector<std::function<void()>>>& rereads() {
    static std::map<std::string, std::vector<std::function<void()>>> r;
    return r;
}

// Its processes asked to end, and made to if they don't within a second and a half.
// (The desktop waits: Reset is what the person just chose, and apps end at once.)
void closeApp(const std::string& id) {
    const auto pids = PidsOfApp(id);
    for (const pid_t p : pids) ::kill(p, SIGTERM);
    for (int i = 0; i < 30; ++i) {
        if (std::none_of(pids.begin(), pids.end(), [](pid_t p) { return ::kill(p, 0) == 0; })) return;
        ::usleep(50'000);
    }
    for (const pid_t p : pids) ::kill(p, SIGKILL);
}

}  // namespace

static constexpr std::string_view kGone = ".removing-";

// An app's folder is out of the way at once; what's in it, thousands of files it may be, is
// deleted aside, not while the desktop waits.
static void discard(const fs::path& bundle) {
    std::string away = (bundle.parent_path() / (std::string(kGone) + "XXXXXX")).string();
    if (!::mkdtemp(away.data())) return (void)fs::remove_all(bundle);
    std::error_code ec;
    fs::rename(bundle, fs::path(away) / bundle.filename(), ec);
    if (ec) { fsn::removeAll(away); fs::remove_all(bundle); return; }
    aside([away] { fsn::removeAll(away); });
}

void AppManagerService::onReset(const std::string& id, std::function<void()> reread) noexcept {
    rereads()[id].push_back(std::move(reread));
}

uint64_t AppManagerService::bytesOf(const std::string& path) noexcept {
    std::error_code ec;
    if (path.empty()) return 0;
    const auto st = fs::symlink_status(path, ec);
    if (ec) return 0;
    if (fs::is_regular_file(st)) return fs::file_size(path, ec);
    if (!fs::is_directory(st)) return 0;
    uint64_t total = 0;
    for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec) && !it->is_symlink(ec)) total += it->file_size(ec);
    return total;
}

namespace {
// What was looked at last (Inspect), and said yes to by the person: the same file, not one put in
// its place while the question was there.
struct Seen {
    std::string path, identifier, name;
    std::array<int64_t, 7> file{};
    bool trusted = false;
};
std::mutex g_seen_mutex;
Seen       g_seen;

std::array<int64_t, 7> whichFile(const std::string& path) noexcept {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return {};
    return {static_cast<int64_t>(st.st_dev), static_cast<int64_t>(st.st_ino), static_cast<int64_t>(st.st_size),
            static_cast<int64_t>(st.st_mtim.tv_sec), static_cast<int64_t>(st.st_mtim.tv_nsec),
            static_cast<int64_t>(st.st_ctim.tv_sec), static_cast<int64_t>(st.st_ctim.tv_nsec)};
}
bool isPackage(const std::string& path) noexcept { return path.size() > 5 && path.ends_with(".xpkg"); }
}  // namespace

shared::AppPackageInfo AppManagerService::inspect(const std::string& path) noexcept try {
    using shared::personal::put;
    shared::AppPackageInfo r{};
    { std::lock_guard lk(g_seen_mutex); g_seen = {}; }
    struct stat st{};
    r.state_ = shared::AppPackageState::Gone;
    if (path.empty() || path[0] != '/' || ::stat(path.c_str(), &st) != 0) return r;
    r.state_ = shared::AppPackageState::NotAnApp;
    Seen now{.path = path, .file = whichFile(path)};
    BundleMeta meta;
    if (S_ISREG(st.st_mode) && isPackage(path)) {
        r.bytes_ = static_cast<uint64_t>(st.st_size);
        // (The one of the app itself, not of anything inside it. argv, no shell.)
        meta = metaOf(runCapped({"tar", "-xOzf", path, "--exclude", "*.xapp/*/*", "--include", "*.xapp/manifest.json"}, 120));
        const auto v = PkgSigningService::VerifyPackage(path);
        now.trusted = v.ok;
        r.signed_ = v.ok ? shared::AppPackageSigned::Trusted : v.has_signature ? shared::AppPackageSigned::Unknown : shared::AppPackageSigned::No;
        put(r.signer_, v.signer);
    } else if (S_ISDIR(st.st_mode) && fs::path(path).extension() == ".xapp") {
        meta = readManifest(path);                         // (one being made: nobody signs a folder)
    }
    if (!meta.valid) return r;
    r.state_ = meta.identifier.starts_with(kReservedIdPrefix) ? shared::AppPackageState::Ours : shared::AppPackageState::Fine;
    r.only_signed_ = isPackage(path) && PkgSigningService::GetPolicy().require_signed_ ? 1 : 0;
    put(r.name_, meta.name);
    put(r.identifier_, meta.identifier);
    put(r.version_, meta.version);
    for (const auto& c : checkedApps())
        if (c.problem.empty() && c.app.id == meta.identifier) put(r.there_, readManifest(c.folder).version);
    now.identifier = meta.identifier;
    now.name = meta.name;
    std::lock_guard lk(g_seen_mutex);
    g_seen = std::move(now);
    return r;
} catch (...) {
    shared::AppPackageInfo r{};
    r.state_ = shared::AppPackageState::NotAnApp;
    return r;
}

int AppManagerService::wipe(const std::string& id) noexcept {
    namespace appdata = fbx::shared::appdata;
    if (!appdata::fits(id) || id == appdata::kDesktop) return -EINVAL;
    closeApp(id);
    AppSettingsService::store().forget(id);
    AppSettingsService::store().back(id);          // (it may keep settings again, as new)
    (void)DataHelper::flush(3000);
    (void)safestore::flush(3000);                  // (nothing of it still to be written after)
    std::error_code ec;
    fs::remove_all(appdata::dirOf(id, false), ec);
    fs::remove_all(appdata::dirOf(id, true), ec);
    if (const auto it = rereads().find(id); it != rereads().end())
        for (const auto& f : it->second) f();
    return 0;
}

// ─── AppManagerService ────────────────────────────────────────────────────────

void AppManagerService::setAppsDir(const std::string& dir) noexcept {
    apps_dir_ = dir;
    aside([dir] {                                          // (what a desktop that ended just then left of one)
        std::error_code ec;
        std::vector<fs::path> left;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().filename().string().starts_with(kGone)) left.push_back(it->path());
        for (const auto& p : left) fsn::removeAll(p);
    });
}

const std::string& AppManagerService::appsDir() noexcept {
    return apps_dir_;
}

void AppManagerService::broadcastProgress(const std::string& identifier,
                                          uint32_t percent,
                                          uint32_t status,
                                          const std::string& message) noexcept {
    using namespace shared;
    XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.AppManager",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(AppManagerOpcode::InstallProgress);

    AppInstallProgress prog{};
    std::strncpy(prog.identifier_, identifier.c_str(), sizeof(prog.identifier_) - 1);
    prog.percent_ = percent;
    prog.status_  = status;
    std::strncpy(prog.message_, message.c_str(), sizeof(prog.message_) - 1);
    std::memcpy(msg.payload_, &prog, sizeof(prog));

    BroadcastXBusMessage(msg);
    std::cout << "[AppManager] " << identifier << " " << percent << "% — " << message << "\n";
}

void AppManagerService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                       const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<AppManagerOpcode>(msg.opcode_)) {

    // ── ListApps ────────────────────────────────────────────────────────────
    case AppManagerOpcode::ListApps: {
        // Requested page index is in first 4 bytes of payload (0 = start)
        uint32_t requested_page = 0;
        std::memcpy(&requested_page, msg.payload_, sizeof(requested_page));

        // Every app that can be used: the system's and the person's (checkedApps,
        // the one list; its own folder alone left out the built-in apps).
        std::vector<fs::path> bundles;
        for (const auto& c : checkedApps())
            if (c.problem.empty()) bundles.emplace_back(c.folder);

        uint32_t total = static_cast<uint32_t>(bundles.size());

        if (total == 0 || requested_page >= total) {
            AppList empty{};
            empty.total_ = total;
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &empty, sizeof(empty));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }

        // Send one entry per response; client calls ListApps with next page index
        const auto& bundle = bundles[requested_page];
        auto meta = readManifest(bundle);
        if (!meta.valid) {
            // Skip invalid bundles by advancing to next
            AppList skip{};
            skip.count_    = 0;
            skip.total_    = total;
            skip.page_     = requested_page;
            skip.has_more_ = (requested_page + 1 < total) ? 1 : 0;
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &skip, sizeof(skip));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }

        AppList list{};
        list.count_    = 1;
        list.total_    = total;
        list.page_     = requested_page;
        list.has_more_ = (requested_page + 1 < total) ? 1 : 0;
        list.app_      = makeAppInfo(bundle, meta);
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &list, sizeof(list));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case AppManagerOpcode::Inspect: {
        AppInstallRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const AppPackageInfo info = inspect(wireString(req.path_));
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &info, sizeof(info));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    // ── Install ─────────────────────────────────────────────────────────────
    case AppManagerOpcode::Install: {
        AppInstallRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string src_path(req.path_, strnlen(req.path_, sizeof(req.path_)));

        // Acknowledge immediately so the client doesn't time out
        uint32_t ack = 1;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &ack, sizeof(ack));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});

        // (On a thread of its own. One after another: two of the same app would be in each other's way.)
        static std::mutex& one = *new std::mutex;
        const std::lock_guard turn(one);
        const AtWork at_work;
        std::string identifier = "unknown";

        broadcastProgress(identifier, 5, 0, "Validating package…");
        Seen seen;
        {
            std::lock_guard lk(g_seen_mutex);
            if (g_seen.path == src_path) seen = std::exchange(g_seen, {});
        }
        static constexpr const char* kOther = "The file has changed since you opened it. Open it again.";
        if (!seen.path.empty() && whichFile(src_path) != seen.file) {
            broadcastProgress(identifier, 0, 2, kOther);
            break;
        }

        // ── Case 1: .xpkg archive ──────────────────────────────────────────
        if (src_path.size() > 5 &&
            src_path.substr(src_path.size() - 5) == ".xpkg") {

            if (!fsn::exists(src_path)) {
                broadcastProgress(identifier, 0, 2,
                    "File not found: " + src_path);
                break;
            }

            // ── Signature verification ─────────────────────────────────────
            broadcastProgress(identifier, 8, 0, "Checking signature…");
            {
                auto policy = PkgSigningService::GetPolicy();
                auto vr     = PkgSigningService::VerifyPackage(src_path);
                if (seen.trusted && !vr.ok) {             // (said to be signed when it was asked about)
                    broadcastProgress(identifier, 0, 2, kOther);
                    break;
                }
                if (vr.ok) {
                    broadcastProgress(identifier, 12, 0,
                        "Signature OK — " + vr.message);
                } else if (policy.require_signed_) {
                    broadcastProgress(identifier, 0, 2,
                        "Signature verification failed: " + vr.message);
                    break;
                } else {
                    // warn only
                    std::cerr << "[AppManager] Warning: " << src_path
                              << " — " << vr.message << "\n";
                }
            }

            // Extract to a temp directory
            std::string tmp_dir = "/tmp/xpkg-extract-XXXXXX";
            {
                char buf[64];
                std::strncpy(buf, tmp_dir.c_str(), sizeof(buf) - 1);
                if (!mkdtemp(buf)) {
                    broadcastProgress(identifier, 0, 2, "Failed to create temp dir");
                    break;
                }
                tmp_dir = buf;
            }

            broadcastProgress(identifier, 20, 0, "Extracting archive…");
            // src_path comes from the client: argv, no shell (tar's -f / -C
            // take the next argument as their value, so not as an option).
            if (spawnArgvRun({"tar", "-xzf", src_path, "-C", tmp_dir}, 300) != 0) {
                broadcastProgress(identifier, 0, 2, "Extraction failed");
                fsn::removeAll(tmp_dir);
                break;
            }

            // Find the .xapp inside the temp dir
            fs::path bundle_in_tmp;
            try {
                for (const auto& e : fs::directory_iterator(tmp_dir)) {
                    if (e.is_directory() && e.path().extension() == ".xapp") {
                        bundle_in_tmp = e.path();
                        break;
                    }
                }
            } catch (...) {}

            if (bundle_in_tmp.empty()) {
                broadcastProgress(identifier, 0, 2,
                    "No .xapp bundle found inside archive");
                fsn::removeAll(tmp_dir);
                break;
            }

            auto meta = readManifest(bundle_in_tmp);
            if (!meta.valid) {
                broadcastProgress(identifier, 0, 2,
                    "Invalid or missing manifest.json");
                fsn::removeAll(tmp_dir);
                break;
            }
            identifier = meta.identifier;
            if (!seen.path.empty() && (meta.identifier != seen.identifier || meta.name != seen.name || whichFile(src_path) != seen.file)) {
                broadcastProgress(identifier, 0, 2, kOther);
                fsn::removeAll(tmp_dir);
                break;
            }

            broadcastProgress(identifier, 50, 0, "Installing " + meta.name + "…");

            const std::string why = installBundle(bundle_in_tmp, apps_dir_, identifier, idIn);
            fsn::removeAll(tmp_dir);
            if (!why.empty()) {
                broadcastProgress(identifier, 0, 2, why);
                break;
            }

            // Register MIME types
            broadcastProgress(identifier, 85, 0, "Registering file associations…");
            MimeService::loadFromAppsDir(apps_dir_);

            broadcastProgress(identifier, 100, 1,
                meta.name + " installed successfully.");

        // ── Case 2: .xapp directory ────────────────────────────────────────
        } else if (fsn::isDirectory(src_path) &&
                   fs::path(src_path).extension() == ".xapp") {

            auto meta = readManifest(src_path);
            if (!meta.valid) {
                broadcastProgress(identifier, 0, 2,
                    "Invalid or missing manifest.json in " + src_path);
                break;
            }
            identifier = meta.identifier;
            broadcastProgress(identifier, 30, 0, "Installing " + meta.name + "…");

            if (const std::string why = installBundle(src_path, apps_dir_, identifier, idIn); !why.empty()) {
                broadcastProgress(identifier, 0, 2, why);
                break;
            }

            broadcastProgress(identifier, 85, 0, "Registering file associations…");
            MimeService::loadFromAppsDir(apps_dir_);
            broadcastProgress(identifier, 100, 1,
                meta.name + " installed successfully.");

        } else {
            broadcastProgress(identifier, 0, 2,
                "Unsupported source: must be a .xpkg file or .xapp directory");
        }
        break;
    }

    // ── Uninstall ────────────────────────────────────────────────────────────
    case AppManagerOpcode::Uninstall: {
        AppUninstallRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string target_id(req.identifier_, strnlen(req.identifier_, sizeof(req.identifier_)));
        const std::string folder(req.folder_, strnlen(req.folder_, sizeof(req.folder_)));
        const bool delete_data = req.delete_data_ == 1;

        // Acknowledge
        uint32_t ack = 1;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &ack, sizeof(ack));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});

        broadcastProgress(target_id, 10, 0, "Locating " + target_id + "…");

        bool found = false;
        try {
            // Only the person's own (never the system's), by its identifier, or a
            // broken one by its folder's name.
            for (const auto& c : checkedApps()) {
                if (c.app.system) continue;
                const fs::path at(c.folder);
                const bool it = folder.empty() ? (!target_id.empty() && c.problem.empty() && c.app.id == target_id)
                                               : at.filename().string() == folder;
                if (!it || at.parent_path() != fs::path(apps_dir_)) continue;
                const std::string name = c.app.name;
                broadcastProgress(target_id, 50, 0, "Removing " + name + "…");
                if (c.problem.empty()) closeApp(c.app.id);
                discard(at);
                if (c.problem.empty()) {
                    MimeService::forget(c.app.id);         // (its files went on being given to it)
                    LoginItemsService::forget(c.app.id);
                    if (delete_data) {                     // (kept, it's there if it's installed again)
                        (void)wipe(c.app.id);
                        AppSandboxService::forgetApp(c.app.id);
                        AppSettingsService::store().forget(c.app.id);
                    }
                }
                fbx::event::info("Uninstalled " + name + (delete_data ? ", its data too" : ", its data kept"));
                broadcastProgress(target_id, 100, 1, name + " uninstalled.");
                found = true;
                break;
            }
        } catch (const std::exception& ex) {
            broadcastProgress(target_id, 0, 2,
                std::string("Removal failed: ") + ex.what());
            break;
        }

        if (!found)
            broadcastProgress(target_id, 0, 2,
                "App not found: " + target_id);
        break;
    }

    // ── ListAll (Settings > Apps) ────────────────────────────────────────────
    case AppManagerOpcode::ListAll: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        // Asked for one app at a time: looked for with the first, the same list for the rest.
        // (By one thread only: the dispatcher's files_worker.)
        static std::vector<CheckedApp> all;
        static std::chrono::steady_clock::time_point looked;
        if (const auto now = std::chrono::steady_clock::now(); page == 0 || all.empty() || now - looked > std::chrono::seconds(5)) {
            all = checkedApps();
            looked = now;
        }
        AppEntry e{};
        e.total_ = static_cast<uint32_t>(all.size());
        if (page < all.size()) {
            namespace appdata = fbx::shared::appdata;
            const CheckedApp& c = all[page];
            e.page_ = page;
            e.has_more_ = page + 1 < all.size() ? 1 : 0;
            e.kind_ = static_cast<uint8_t>(!c.problem.empty() ? AppKind::Broken : c.app.system ? AppKind::System : AppKind::Mine);
            const bool has_id = c.problem.empty() && appdata::fits(c.app.id);
            e.running_ = has_id && !PidsOfApp(c.app.id).empty() ? 1 : 0;
            std::strncpy(e.identifier_, c.app.id.size() < sizeof(e.identifier_) ? c.app.id.c_str() : "", sizeof(e.identifier_) - 1);
            std::strncpy(e.name_, c.app.name.c_str(), sizeof(e.name_) - 1);
            std::strncpy(e.version_, c.version.c_str(), sizeof(e.version_) - 1);
            if (has_id) {
                e.data_bytes_ = bytesOf(appdata::dirOf(c.app.id, false));
                e.cache_bytes_ = bytesOf(appdata::dirOf(c.app.id, true));
                e.settings_bytes_ = bytesOf(AppSettingsService::store().fileOf(c.app.id));
            }
            std::strncpy(e.problem_, c.problem.c_str(), sizeof(e.problem_) - 1);
            const std::string folder = fs::path(c.folder).filename().string();
            std::strncpy(e.folder_, folder.size() < sizeof(e.folder_) ? folder.c_str() : "", sizeof(e.folder_) - 1);
        }
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &e, sizeof(e));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    // ── Reset ────────────────────────────────────────────────────────────────
    case AppManagerOpcode::Reset: {
        AppIdentifierRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const std::string id(req.identifier_, strnlen(req.identifier_, sizeof(req.identifier_)));
        AppDone done{};
        const auto all = checkedApps();
        const auto it = std::find_if(all.begin(), all.end(), [&](const CheckedApp& c) { return c.problem.empty() && c.app.id == id; });
        done.result_ = it == all.end() ? -ENOENT : wipe(id);
        if (done.result_ == 0) fbx::event::info("Reset " + it->app.name + ": what it kept is deleted");
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &done, sizeof(done));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    // ── GetAppInfo ───────────────────────────────────────────────────────────
    case AppManagerOpcode::GetAppInfo: {
        AppIdentifierRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string target_id(req.identifier_, strnlen(req.identifier_, sizeof(req.identifier_)));

        AppList result{};
        try {
            if (fs::exists(apps_dir_)) {
                for (const auto& e : fs::directory_iterator(apps_dir_)) {
                    if (!e.is_directory() || e.path().extension() != ".xapp") continue;
                    auto meta = readManifest(e.path());
                    if (!meta.valid || meta.identifier != target_id) continue;
                    result.count_    = 1;
                    result.total_    = 1;
                    result.has_more_ = 0;
                    result.app_      = makeAppInfo(e.path(), meta);
                    break;
                }
            }
        } catch (...) {}

        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &result, sizeof(result));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[AppManager] Unknown opcode 0x" << std::hex << msg.opcode_
                  << std::dec << "\n";
        break;
    }
}

// ─── Remote catalog methods ───────────────────────────────────────────────────

shared::AppManagerCatalogState AppManagerService::updateCatalog() noexcept {
    shared::AppManagerCatalogState st{};
    std::strncpy(st.catalog_url_, kCatalogUrl, sizeof(st.catalog_url_)-1);

    const char* home = std::getenv("HOME");
    if (!home) { st.error_ = 1; std::strncpy(st.error_msg_, "HOME not set", 12); return st; }

    const fs::path cache = fbx::shared::appdata::cache(fbx::shared::appdata::kDesktop, "catalog.json");

    // Through xfetch, capped so a missing repo/DNS never stalls the caller.
    const bool fetched = FetchBroker::fetchToFile(kCatalogUrl, cache.string(), std::chrono::seconds(20));

    if (fetched && fsn::exists(cache)) {
        {
            const std::lock_guard lock(g_catalog_mutex);
            loadCatalogFromDisk();
            st.total_packages_ = static_cast<uint32_t>(g_catalog.size());
        }
        st.last_updated_   = static_cast<uint32_t>(std::time(nullptr));
    } else {
        st.error_ = 1;
        std::strncpy(st.error_msg_, "Catalog download failed", 23);
    }
    return st;
}

shared::AppManagerRemotePage AppManagerService::listRemote(uint32_t page) noexcept {
    const std::lock_guard lock(g_catalog_mutex);
    if (g_catalog.empty()) loadCatalogFromDisk();
    return buildRemotePage(g_catalog, page);
}

shared::AppManagerRemotePage AppManagerService::searchRemote(
        const shared::AppManagerSearchRequest& req) noexcept {
    const std::lock_guard lock(g_catalog_mutex);
    if (g_catalog.empty()) loadCatalogFromDisk();

    using shared::lowerCase;
    const std::string ql = lowerCase(wireString(req.query_));

    std::vector<CatalogEntry> matches;
    for (const auto& e : g_catalog) {
        if (lowerCase(e.name).find(ql) != std::string::npos ||
            lowerCase(e.description).find(ql) != std::string::npos ||
            lowerCase(e.identifier).find(ql) != std::string::npos)
            matches.push_back(e);
    }
    return buildRemotePage(matches, req.page_);
}

void AppManagerService::installRemote(
        const shared::AppManagerRemoteInstallRequest& req,
        std::shared_ptr<IpcSocket> requester) noexcept {
    std::string url  = wireString(req.download_url_);
    std::string id   = wireString(req.identifier_);

    // The identifier is interpolated into a filesystem path below — reject
    // anything but a safe app-id charset so it can't traverse the path or
    // smuggle shell metacharacters.
    bool id_ok = !id.empty() && id.size() <= 128 &&
        std::all_of(id.begin(), id.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '.' || c == '_' || c == '-';
        });
    if (!id_ok) {
        BroadcastInstallProgress(id, 0, 2, "The app's name isn't one that can be used.");
        return;
    }

    // If download_url not provided, look it up from in-memory catalog
    if (url.empty()) {
        const std::lock_guard lock(g_catalog_mutex);
        for (const auto& e : g_catalog) {
            if (e.identifier == id) { url = e.download_url; break; }
        }
    }

    // Through xfetch: the URL (from the catalog or the client) must be on a
    // host the compositor's fetch policy allows — no longer any host at all —
    // and nothing here goes through a shell.
    aside([url, id, requester]() {
        const AtWork at_work;
        // A folder of our own: by one name in /tmp, another user's file could be in its way.
        char folder[] = "/tmp/freebsdx-remote-XXXXXX";
        if (!::mkdtemp(folder)) { BroadcastInstallProgress(id, 0, 2, "Failed to create temp dir"); return; }
        const std::string tmp = std::string(folder) + "/" + id + ".xpkg";
        struct Gone { std::string folder; ~Gone() { fsn::removeAll(folder); } } const gone{folder};
        try {
            BroadcastInstallProgress(id, 10, 0, "Downloading the app…");
            if (!FetchBroker::fetchToFile(url, tmp, std::chrono::seconds(600)) || !fs::exists(tmp)) {
                BroadcastInstallProgress(id, 0, 2, "It couldn't be downloaded. Is this computer online?");
                return;
            }
            // Who made it, if it says so. (Never fetched: with "signed ones only" set, none could be installed.)
            (void)FetchBroker::fetchToFile(url + ".minisig", tmp + ".minisig", std::chrono::seconds(30));
            BroadcastInstallProgress(id, 50, 0, "Installing the app…");
            shared::AppInstallRequest ireq{};
            std::strncpy(ireq.path_, tmp.c_str(), sizeof(ireq.path_)-1);
            shared::XBusMessage fake_msg{};
            fake_msg.magic_ = shared::XBUS_MAGIC;
            std::strncpy(fake_msg.service_name_, "com.freebsdx.AppManager",
                         sizeof(fake_msg.service_name_)-1);
            fake_msg.opcode_ = static_cast<uint32_t>(shared::AppManagerOpcode::Install);
            std::memcpy(fake_msg.payload_, &ireq, sizeof(ireq));
            AppManagerService::ProcessMessage(requester, fake_msg);
        } catch (...) {
            BroadcastInstallProgress(id, 0, 2, "Internal error");
        }
    });
}

} // namespace fbx::xserver
