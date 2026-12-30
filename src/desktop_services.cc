#include "xserver/at_work.h"
#include "xserver/aside.h"
#include "xkit/translator.h"
#include "xserver/fetch_policy.h"
#include "xserver/mini_json.h"
#include "xserver/wire_string.h"
#include "xserver/desktop_services.h"
#include "xserver/peer_identity.h"
#include "xserver/desktop_parse.h"
#include "xserver/applimit_parse.h"
#include "xserver/app_sandbox_service.h"
#include "xserver/async_shell.h"
#include "xserver/config_service.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"
#include "shared/personal_data.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <strings.h>
#include <ctime>
#include <filesystem>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

namespace fbx::xserver {

namespace {

using namespace svc;
using userfiles::homeDir;
using userfiles::readFile;

// ── AppPerms ─────────────────────────────────────────────────────────────────

std::function<std::string()> g_apps_dir;
std::string g_system_apps_dir;

// ── Backup ───────────────────────────────────────────────────────────────────

std::mutex            g_backup_mu;
std::set<std::string> g_backup_running;   // job ids

std::vector<desktop::BackupJob> backupJobs() {
    std::string home = homeDir();
    return desktop::parseBackupJobs(readFile(home + "/.config/freebsdx/backups").value_or(""), home);
}

std::string localStamp(std::time_t t, const char* fmt) {
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), fmt, &tm);
    return buf;
}

// Everything in `source` into the tar.gz `into`, but for `without` ("./.cache") and what's in it:
// tar's exit status, or -1. tar is told each name: finding them itself, it stops at the first
// file it may not read, and what comes after, in the folders it had yet to look into too, isn't
// in the archive. `left`: there was a folder that can't be looked into (tar doesn't mind that).
int tarOf(const std::string& source, const std::string& into, const std::vector<std::string>& without, bool& left) {
    const auto look = [&](const std::string& rel) { return ::opendir((source + "/" + rel).c_str()); };
    DIR* d = look(".");
    if (!d) return -1;
    std::vector<std::string> args{"/usr/bin/tar", "--null", "-n", "-czf", into, "-C", source, "-T", "-"};
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    int names[2];
    if (::pipe2(names, O_CLOEXEC) != 0) { ::closedir(d); return -1; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, names[0], STDIN_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    pid_t pid = -1;
    const int bad = ::posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(names[0]);
    if (bad) { ::close(names[1]); ::closedir(d); return -1; }
    // (As tar takes them, not all at first: over an hour, many would be gone by their turn.)
    const auto say = [&](const std::string& name) {
        for (size_t at = 0; at <= name.size();) {               // (its end, a NUL, too)
            const ssize_t n = ::write(names[1], name.c_str() + at, name.size() + 1 - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;                           // (tar has ended: it says why)
            at += static_cast<size_t>(n);
        }
        return true;
    };
    bool going = say(".");
    std::vector<std::string> folders{"."};
    while (going && !folders.empty()) {
        const std::string in = std::move(folders.back());
        folders.pop_back();
        if (!d) d = look(in);
        if (!d) { left |= errno != ENOENT; continue; }
        errno = 0;
        while (const dirent* e = going ? ::readdir(d) : nullptr) {
            const std::string name = in + "/" + e->d_name;
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0 ||
                std::find(without.begin(), without.end(), name) != without.end())
                continue;
            struct stat st{};
            const bool folder = e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && ::fstatat(::dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode));
            going = say(name);
            if (folder) folders.push_back(name);
            errno = 0;
        }
        if (going && errno != 0) left = true;                   // (a damaged disk: the rest of it isn't known)
        ::closedir(std::exchange(d, nullptr));
    }
    if (d) ::closedir(d);
    ::close(names[1]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void runBackup(desktop::BackupJob job, std::string id) {
    aside([job = std::move(job), id] {
        const AtWork at_work;
        std::error_code ec;
        std::filesystem::create_directories(job.destination, ec);
        std::time_t now = std::time(nullptr);
        std::string archive = job.destination + "/" + desktop::slug(job.name) + "-" +
                              localStamp(now, "%Y%m%d-%H%M%S") + ".tar.gz";
        // Its own name once it's whole; and what's in a home folder is for its owner only
        // (tar keeps the rights of a file that's there).
        const std::string part = archive + ".part";
        ::close(::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
        std::vector<std::string> without{"./.cache"};
        if (auto rel = desktop::relativeInside(job.source, job.destination); !rel.empty()) without.push_back("./" + rel);
        LOG_INFO("BackupService: '{}' → {}", job.name, archive);
        bool shut = false;                                      // a folder that can't be looked into
        const int rc = tarOf(job.source, part, without, shut);
        // One file it may not read (left by a command run as root) and tar says 1, as for a full
        // disk; but it goes on, and what it wrote is whole. All of that was thrown away.
        const bool left_out = rc == 1 && spawnArgvStatus({"/usr/bin/gzip", "-t", part}) == 0;
        const bool some_left = left_out || (rc == 0 && shut);
        const bool ok = (rc == 0 || left_out) && ::rename(part.c_str(), archive.c_str()) == 0;
        if (ok && some_left) {
            LOG_WARN("BackupService: '{}' left out what couldn't be read", job.name);
            svc::tell({"System", {"The backup {0} is missing some files", job.name}, "They couldn't be read. The others are in it.", 10000, true});
        }
        if (!ok) {
            LOG_WARN("BackupService: '{}' failed (tar exit {})", job.name, rc);
            svc::tell({"System", {"The backup {0} failed", job.name}, "Is the disk it goes to connected, and is there room on it?", 10000, true});   // (in the list too: it may take an hour)
            ::unlink(part.c_str());
        }
        ConfigService::set("backup." + id + ".last", localStamp(now, "%Y-%m-%d %H:%M"));
        ConfigService::set("backup." + id + ".status", ok ? "0" : "2");
        {
            std::lock_guard lk(g_backup_mu);
            g_backup_running.erase(id);
        }
        broadcast<char>("com.freebsdx.Backup", static_cast<uint32_t>(shared::BackupOpcode::JobStateChanged), nullptr);
    });
}

// ── AudioEq ──────────────────────────────────────────────────────────────────

std::function<void(const eq::Gains&)> g_eq_apply;

shared::AudioEqConfig loadEq() {
    shared::AudioEqConfig c{};
    uint32_t preset = static_cast<uint32_t>(std::strtoul(ConfigService::get("audioeq.preset", "0").c_str(), nullptr, 10));
    c.preset_ = static_cast<uint8_t>(preset > eq::kCustom ? eq::kFlat : preset);
    eq::Gains g = eq::presetGains(c.preset_);
    if (c.preset_ == eq::kCustom) {
        std::string s = ConfigService::get("audioeq.gains", "0,0,0,0,0");
        size_t start = 0;
        for (int b = 0; b < eq::kBands && start <= s.size(); ++b) {
            size_t comma = s.find(',', start);
            g[b] = static_cast<int8_t>(std::atoi(s.substr(start, comma - start).c_str()));
            start = comma == std::string::npos ? s.size() + 1 : comma + 1;
        }
        g = eq::clampGains(g);
    }
    std::memcpy(c.gains_, g.data(), eq::kBands);
    return c;
}

eq::Gains gainsOf(const shared::AudioEqConfig& c) {
    eq::Gains g{};
    std::memcpy(g.data(), c.gains_, eq::kBands);
    return g;
}

}  // namespace

std::string userAppsDir() noexcept { return g_apps_dir ? g_apps_dir() : "./apps"; }
std::string systemAppsDir() noexcept { return g_system_apps_dir.empty() ? userAppsDir() : g_system_apps_dir; }

std::vector<CheckedApp> checkedApps() noexcept {
    std::vector<CheckedApp> out;
    const std::string user = userAppsDir(), sys = systemAppsDir();
    const auto taken = [&](const std::string& id) {
        return std::any_of(out.begin(), out.end(), [&](const CheckedApp& o) { return o.problem.empty() && o.app.id == id; });
    };
    auto scan = [&](const std::string& dir, bool system) {
        std::error_code ec;
        std::vector<std::filesystem::path> bundles;
        for (const auto& de : std::filesystem::directory_iterator(dir, ec))
            if (de.path().extension() == ".xapp") bundles.push_back(de.path());
        std::sort(bundles.begin(), bundles.end());                 // (the same one first each time)
        for (const auto& b : bundles) {
            CheckedApp c;
            c.folder = b.string();
            c.app.system = system;
            const auto json = readFile((b / "manifest.json").string());
            if (!json) {
                c.app.name = b.stem().string();
                c.problem = "Its manifest is missing or can't be read";
                out.push_back(std::move(c));
                continue;
            }
            c.app.id = desktop::jsonString(*json, "identifier");
            c.app.name = desktop::jsonString(*json, "name");
            c.version = desktop::jsonString(*json, "version");
            if (!system) c.app.hosts = fetch_policy::appHosts(mini_json::array(*json, "network"));
            c.app.user_servers = desktop::jsonString(*json, "servers") == "user";
            const std::string exe = desktop::jsonString(*json, "executable");
            if (!exe.empty()) c.app.exec = std::filesystem::absolute(b / exe, ec).string();
            c.app.base = exe.empty() ? b.stem().string() : std::filesystem::path(exe).filename().string();
            for (char& ch : c.app.base) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            const auto runs = [](const std::string& f) { return !f.empty() && ::access(f.c_str(), X_OK) == 0 && std::filesystem::is_regular_file(f); };
            const std::string& own = peer::ownDirectory();
            const bool program = runs(c.app.exec) ||
                                 (system && (runs(own + c.app.base) || runs(own + c.app.base + "_app")));
            if (c.app.name.empty()) c.app.name = b.stem().string();
            if (desktop::jsonString(*json, "name").empty()) c.problem = "Its manifest gives it no name";
            else if (c.app.id.empty()) c.problem = "Its manifest gives it no identifier";
            else if (c.app.id.size() >= 32) c.problem = "Its identifier is too long (31 letters at most)";
            else if (!system && c.app.id.rfind(kReservedIdPrefix, 0) == 0)
                c.problem = "Its identifier is one only the system's apps may have";
            else if (taken(c.app.id)) c.problem = "Another app already has its identifier";
            else if (!program) c.problem = "Its program is missing or can't be run";
            out.push_back(std::move(c));
        }
    };
    scan(sys, true);
    std::error_code ec;
    if (user != sys && !std::filesystem::equivalent(user, sys, ec)) scan(user, false);
    std::sort(out.begin(), out.end(), [](const CheckedApp& a, const CheckedApp& b) { return a.app.name < b.app.name; });
    return out;
}

std::vector<InstalledApp> installedApps() noexcept {
    std::vector<InstalledApp> out;
    for (auto& c : checkedApps())
        if (c.problem.empty()) out.push_back(std::move(c.app));
    return out;
}

// Which of the system's own apps a program is doesn't change, and finding out reads every
// app's manifest: once for each. (An app from outside is looked for each time.)
static std::mutex g_own_apps_mutex;
static std::map<std::string, std::string> g_own_apps;   // program → identifier
static std::map<std::string, std::string> g_own_names;  // identifier → name

void learnAppNames() noexcept {
    const auto apps = installedApps();
    const std::string& dir = peer::ownDirectory();
    for (const auto& a : apps) {
        if (!a.system) continue;
        {
            std::lock_guard lk(g_own_apps_mutex);
            g_own_names.emplace(a.id, a.name);
        }
        for (const std::string& path : {dir.empty() ? std::string() : dir + a.base, dir.empty() ? std::string() : dir + a.base + "_app", "/usr/local/bin/" + a.base}) {
            char real[PATH_MAX];
            if (path.empty() || !::realpath(path.c_str(), real)) continue;
            std::lock_guard lk(g_own_apps_mutex);
            g_own_apps.emplace(real, a.id);                          // (the first one's, as below)
        }
    }
}

std::string verifiedAppId(int fd) noexcept {
    const std::string exe = peer::executable(fd);
    if (exe.empty()) return {};
    // A program of the desktop's that's no app (the Wayland bridge, a helper) is found in none of
    // them: remembered as well, or every file opened with an app read them all again, once for
    // each such program, while input waited. For a minute: a manifest may have been unreadable.
    static std::map<std::string, std::chrono::steady_clock::time_point> no_app;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lk(g_own_apps_mutex);
        if (const auto it = g_own_apps.find(exe); it != g_own_apps.end()) return it->second;
        if (const auto it = no_app.find(exe); it != no_app.end() && now - it->second < std::chrono::minutes(1)) return {};
    }
    for (const auto& a : installedApps()) {
        if (a.system && peer::isBuiltin(exe, a.base)) {              // out/<base>[_app], installed
            std::lock_guard lk(g_own_apps_mutex);
            return g_own_apps[exe] = a.id;
        }
        char real[PATH_MAX];
        if (!a.exec.empty() && ::realpath(a.exec.c_str(), real) && exe == real) return a.id;   // the bundle's binary
    }
    if (const std::string& dir = peer::ownDirectory(); !dir.empty() && exe.starts_with(dir)) {   // (no other: it may be put in as an app any time)
        std::lock_guard lk(g_own_apps_mutex);
        no_app[exe] = now;
    }
    return {};
}

std::string programName(int fd) noexcept {
    if (const std::string id = verifiedAppId(fd); !id.empty()) {
        {
            std::lock_guard lk(g_own_apps_mutex);
            if (const auto it = g_own_names.find(id); it != g_own_names.end()) return it->second;
        }
        for (const auto& a : installedApps()) if (a.id == id) return a.name;
    }
    const std::string exe = peer::executable(fd);
    return exe.substr(exe.rfind('/') + 1);                       // (npos + 1 = 0)
}

void setUserAppsDir(std::function<std::string()> apps_dir) noexcept {
    g_apps_dir = std::move(apps_dir);
}

void setSystemAppsDir(std::string dir) noexcept {
    g_system_apps_dir = std::move(dir);
}

// ── BackupService ────────────────────────────────────────────────────────────

void BackupService::handleMessage(const shared::XBusMessage& msg,
                                  std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::BackupOpcode;
    constexpr const char* kName = "com.freebsdx.Backup";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListJobs: {
        auto jobs = backupJobs();
        uint32_t page = readPage(msg);
        shared::BackupJobPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(jobs.size());
        if (page < jobs.size()) {
            const auto& j = jobs[page];
            std::string id = desktop::jobId(j);
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < jobs.size() ? 1u : 0u;
            shared::personal::put(pg.name_, j.name);
            std::strncpy(pg.id_, id.c_str(), sizeof(pg.id_) - 1);
            std::strncpy(pg.last_run_, ConfigService::get("backup." + id + ".last").c_str(), sizeof(pg.last_run_) - 1);
            std::strncpy(pg.next_run_, "Manual", sizeof(pg.next_run_) - 1);
            bool running;
            {
                std::lock_guard lk(g_backup_mu);
                running = g_backup_running.count(id) != 0;
            }
            pg.status_ = running ? 1u
                       : static_cast<uint32_t>(std::strtoul(ConfigService::get("backup." + id + ".status", "0").c_str(), nullptr, 10));
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::RunJob: {
        shared::BackupJobRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.id_[sizeof(req.id_) - 1] = '\0';
        bool started = false, there = false;
        for (auto& j : backupJobs()) {
            if (desktop::jobId(j) != req.id_) continue;
            there = true;
            {
                std::lock_guard lk(g_backup_mu);
                if (g_backup_running.count(req.id_)) break;   // already running
                g_backup_running.insert(req.id_);
            }
            runBackup(std::move(j), req.id_);
            started = true;
            break;
        }
        if (!started) LOG_WARN("BackupService: not starting job '{}'", req.id_);
        if (!there) tellUser("System", "The backup didn't start", "It isn't in the list any more.");
        ack(msg, client, kName);
        if (started) broadcast<char>(kName, static_cast<uint32_t>(O::JobStateChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── GameControllerService ────────────────────────────────────────────────────

void GameControllerService::handleMessage(const shared::XBusMessage& msg,
                                          std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::GameControllerOpcode;
    constexpr const char* kName = "com.freebsdx.GameController";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListControllers: {
        std::vector<desktop::EvdevDevice> pads;
        for (auto& d : desktop::parseEvdevSysctl(spawnArgvCapture({"sysctl", "kern.evdev.input"})))
            if (desktop::isGameController(d)) pads.push_back(std::move(d));
        uint32_t page = readPage(msg);
        shared::GameControllerPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(pads.size());
        if (page < pads.size()) {
            const auto& d = pads[page];
            pg.valid_         = 1;
            pg.has_more_      = page + 1 < pads.size() ? 1u : 0u;
            pg.controller_id_ = desktop::controllerId(d);
            pg.battery_pct_   = 0xFFFFFFFFu;   // not exposed via evdev sysctls
            pg.connection_    = d.bustype == desktop::kBusBluetooth ? 1u : 0u;
            std::strncpy(pg.name_, d.name.c_str(), sizeof(pg.name_) - 1);
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::CalibrateController:
    case O::ForgetController:
        LOG_INFO("GameControllerService: {} isn't available on FreeBSD (no calibration; pair/unpair in Bluetooth)",
                 static_cast<O>(msg.opcode_) == O::CalibrateController ? "calibrate" : "forget");
        ack(msg, client, kName);
        break;
    default: break;
    }
}

namespace {
std::function<bool()>     g_overlay_visible;
std::function<void(bool)> g_overlay_show;

}  // namespace

// ── AppTimeLimitService ──────────────────────────────────────────────────────

namespace {

constexpr const char* kLimitsKey   = "applimit.limits";     // id=minutes
constexpr const char* kUsageKey    = "applimit.usage";      // day|id=secs
constexpr const char* kNotifiedKey = "applimit.notified";   // day|id;id
constexpr const char* kExtraKey    = "applimit.extra";      // day|id=minutes granted today

std::mutex g_limit_mu;
AppTimeLimitService::Notify g_limit_notify;
AppTimeLimitService::CloseApp g_limit_close;
std::string g_usage_day;
std::map<std::string, uint32_t> g_usage;          // today's seconds by app id
std::chrono::steady_clock::time_point g_usage_saved{};

// Load today's usage (or start fresh on a new day). Caller holds g_limit_mu.
void syncDay(const std::string& today) {
    if (g_usage_day == today) return;
    g_usage_day = today;
    g_usage = applimit::parseUsage(ConfigService::get(kUsageKey), today);
}

// An installed app by display name (case-insensitive) or identifier.
const InstalledApp* findApp(const std::vector<InstalledApp>& apps, std::string_view name) {
    auto lower = [](std::string_view v) {
        std::string o(v);
        for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return o;
    };
    std::string want = lower(name);
    for (const auto& a : apps)
        if (lower(a.name) == want || a.id == name) return &a;
    return nullptr;
}

}  // namespace

void AppTimeLimitService::init(Notify notify, CloseApp close_app) noexcept {
    std::lock_guard lk(g_limit_mu);
    g_limit_notify = std::move(notify);
    g_limit_close  = std::move(close_app);
}

void AppTimeLimitService::tick(const std::string& app_id, uint32_t seconds) noexcept {
    if (app_id.empty() || seconds == 0) return;
    std::lock_guard lk(g_limit_mu);
    const std::string today = applimit::dayKey(std::time(nullptr));
    syncDay(today);
    const uint32_t after = g_usage[app_id] += seconds;

    auto limits = applimit::parseMap(ConfigService::get(kLimitsKey));
    auto extra  = applimit::parseUsage(ConfigService::get(kExtraKey), today);
    bool hit = false;
    auto it = limits.find(app_id);
    uint32_t allowed = it == limits.end() ? 0 : it->second + (extra.count(app_id) ? extra[app_id] : 0);
    // (Over it and not said yet, not only as it's crossed: a limit may be set below what's used.)
    if (it != limits.end() && applimit::over(after, allowed)) {
        auto told = applimit::parseNotified(ConfigService::get(kNotifiedKey), today);
        if (told.insert(app_id).second) {
            ConfigService::set(kNotifiedKey, applimit::formatNotified(today, told));
            std::string name = app_id;
            for (const auto& a : installedApps()) if (a.id == app_id) name = a.name;
            LOG_INFO("AppTimeLimit: {} reached its {} min limit", name, it->second);
            if (g_limit_notify)
                g_limit_notify(xkit::tr("Time limit reached"),
                               xkit::trf("{0}: today's {1}-minute limit is up.", {xkit::tr(name), std::to_string(it->second)}));
            // The shell's "Time's up" card: close the app or allow more time.
            shared::AppTimeLimitReached r{};
            std::strncpy(r.app_id_, app_id.c_str(), sizeof(r.app_id_) - 1);
            std::strncpy(r.app_name_, name.c_str(), sizeof(r.app_name_) - 1);
            r.limit_minutes_ = it->second;
            broadcast("com.freebsdx.AppTimeLimit",
                      static_cast<uint32_t>(shared::AppTimeLimitOpcode::LimitReached), &r);
            hit = true;
        }
    }
    // Persist about once a minute (and right away when a limit is hit).
    auto now = std::chrono::steady_clock::now();
    if (hit || now - g_usage_saved >= std::chrono::minutes(1)) {
        ConfigService::set(kUsageKey, applimit::formatUsage(today, g_usage));
        g_usage_saved = now;
    }
}

void AppTimeLimitService::handleMessage(const shared::XBusMessage& msg,
                                        std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AppTimeLimitOpcode;
    constexpr const char* kName = "com.freebsdx.AppTimeLimit";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListLimits: {
        auto limits = applimit::parseMap(ConfigService::get(kLimitsKey));
        std::vector<std::pair<std::string, uint32_t>> rows(limits.begin(), limits.end());
        auto apps = installedApps();
        uint32_t page = readPage(msg);
        shared::AppTimeLimitPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(rows.size());
        if (page < rows.size()) {
            const auto& [id, minutes] = rows[page];
            const InstalledApp* a = findApp(apps, id);
            std::string name = a ? a->name : id;
            uint32_t used;
            {
                std::lock_guard lk(g_limit_mu);
                syncDay(applimit::dayKey(std::time(nullptr)));
                used = g_usage.count(id) ? g_usage[id] : 0;
            }
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < rows.size() ? 1u : 0u;
            std::strncpy(pg.app_name_, name.c_str(), sizeof(pg.app_name_) - 1);
            pg.limit_minutes_      = minutes;
            pg.used_minutes_today_ = used / 60;
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::ListUsage: {
        std::vector<std::pair<std::string, uint32_t>> rows;
        {
            std::lock_guard lk(g_limit_mu);
            syncDay(applimit::dayKey(std::time(nullptr)));
            rows.assign(g_usage.begin(), g_usage.end());
        }
        std::ranges::stable_sort(rows, [](const auto& a, const auto& b) { return a.second > b.second; });
        auto limits = applimit::parseMap(ConfigService::get(kLimitsKey));
        const uint32_t page = readPage(msg);
        shared::AppTimeLimitPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(rows.size());
        if (page < rows.size()) {
            const auto& [id, secs] = rows[page];
            const auto apps = installedApps();
            const InstalledApp* a = findApp(apps, id);
            const std::string name = a ? a->name : id;
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < rows.size() ? 1u : 0u;
            std::strncpy(pg.app_name_, name.c_str(), sizeof(pg.app_name_) - 1);
            pg.limit_minutes_      = limits.contains(id) ? limits[id] : 0;
            pg.used_minutes_today_ = secs / 60;
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::SetLimit:
    case O::RemoveLimit: {
        bool set = static_cast<O>(msg.opcode_) == O::SetLimit;
        char name_buf[64] = {};
        uint32_t minutes = 0;
        if (set) {
            shared::AppTimeLimitSetRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            std::memcpy(name_buf, req.app_name_, sizeof(name_buf) - 1);
            minutes = req.limit_minutes_;
        } else {
            shared::AppTimeLimitRemoveRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            std::memcpy(name_buf, req.app_name_, sizeof(name_buf) - 1);
        }
        auto apps = installedApps();
        const InstalledApp* a = findApp(apps, name_buf);
        auto limits = applimit::parseMap(ConfigService::get(kLimitsKey));
        // An app that's gone is in the list by its identifier, and its limit can go too. So is one
        // of FreeBSD's own (Firefox): it can have a limit once it has been used today.
        std::string id = a ? a->id : !set && limits.contains(name_buf) ? name_buf : "";
        if (set && !a) {
            std::lock_guard lk(g_limit_mu);
            syncDay(applimit::dayKey(std::time(nullptr)));
            for (const auto& [used, secs] : g_usage)
                if (::strcasecmp(used.c_str(), name_buf) == 0) id = used;
        }
        bool ok = !id.empty() && (!set || (minutes >= 1 && minutes <= 24 * 60));
        if (ok) {
            if (set) limits[id] = minutes;
            else ok = limits.erase(id) > 0;
            if (ok) ConfigService::set(kLimitsKey, applimit::formatMap(limits));
        }
        if (ok) {
            // From now on it's the new limit, whatever was said or allowed today for the old one.
            std::lock_guard lk(g_limit_mu);
            const std::string today = applimit::dayKey(std::time(nullptr));
            auto told = applimit::parseNotified(ConfigService::get(kNotifiedKey), today);
            if (told.erase(id)) ConfigService::set(kNotifiedKey, applimit::formatNotified(today, told));
            auto extra = applimit::parseUsage(ConfigService::get(kExtraKey), today);
            if (extra.erase(id)) ConfigService::set(kExtraKey, applimit::formatUsage(today, extra));
        }
        if (!ok) {
            LOG_WARN("AppTimeLimit: can't {} limit for '{}'", set ? "set" : "remove", name_buf);
            tellUser("Screen Time", set ? "No limit is set" : "The limit wasn't removed",
                     !a && id.empty() ? Words("There's no app called {0}.", name_buf) : set ? Words("It needs the name of an app, and 1 to 1440 minutes.") : Words("It isn't in the list any more."));
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::LimitsChanged), nullptr);
        break;
    }
    case O::Extend:
    case O::CloseApp: {
        shared::AppTimeLimitAppRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.app_id_[sizeof(req.app_id_) - 1] = '\0';
        const std::string id = wireString(req.app_id_);
        if (static_cast<O>(msg.opcode_) == O::Extend) {
            if (!id.empty() && req.minutes_ >= 1 && req.minutes_ <= 240) {
                std::lock_guard lk(g_limit_mu);
                const std::string today = applimit::dayKey(std::time(nullptr));
                auto extra = applimit::parseUsage(ConfigService::get(kExtraKey), today);
                extra[id] += req.minutes_;
                // Pressed long after the card came: that many minutes from now, not from then.
                syncDay(today);
                const auto limits = applimit::parseMap(ConfigService::get(kLimitsKey));
                const auto it = limits.find(id);
                const uint32_t used = g_usage.contains(id) ? g_usage[id] : 0;
                if (it != limits.end() && applimit::over(used, it->second + extra[id])) extra[id] = used / 60 - it->second + req.minutes_;
                ConfigService::set(kExtraKey, applimit::formatUsage(today, extra));
                // Let the card come back when the extra time runs out.
                auto told = applimit::parseNotified(ConfigService::get(kNotifiedKey), today);
                if (told.erase(id)) ConfigService::set(kNotifiedKey, applimit::formatNotified(today, told));
                LOG_INFO("AppTimeLimit: {} more minutes today for {}", req.minutes_, id);
            }
        } else {
            CloseApp close;
            { std::lock_guard lk(g_limit_mu); close = g_limit_close; }
            if (!id.empty() && close) close(id);
        }
        ack(msg, client, kName);
        break;
    }
    default: break;
    }
}

// ── AudioEqService ───────────────────────────────────────────────────────────

void AudioEqService::init(std::function<void(const eq::Gains&)> apply) noexcept {
    g_eq_apply = std::move(apply);
    if (g_eq_apply) g_eq_apply(gainsOf(loadEq()));
}

void AudioEqService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AudioEqOpcode;
    constexpr const char* kName = "com.freebsdx.AudioEq";
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetEq: {
        auto c = loadEq();
        reply(msg, client, kName, msg.opcode_, &c);
        break;
    }
    case O::SetEq: {
        shared::AudioEqConfig req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint8_t preset = req.preset_ > eq::kCustom ? eq::kCustom : req.preset_;
        ConfigService::set("audioeq.preset", std::to_string(preset));
        if (preset == eq::kCustom) {
            eq::Gains g = eq::clampGains(gainsOf(req));
            std::string s;
            for (int b = 0; b < eq::kBands; ++b) s += (b ? "," : "") + std::to_string(g[b]);
            ConfigService::set("audioeq.gains", s);
        }
        auto c = loadEq();
        if (g_eq_apply) g_eq_apply(gainsOf(c));
        ack(msg, client, kName);
        broadcast(kName, static_cast<uint32_t>(O::EqChanged), &c);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
