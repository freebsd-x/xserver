#include "xserver/settings_reset.h"
#include "xserver/user_services.h"
#include "xserver/user_parse.h"
#include "xserver/async_shell.h"
#include "xserver/xbus_reply.h"
#include "xserver/config_service.h"
#include "xserver/user_files.h"
#include "shared/user_env.h"
#include "shared/autostart.h"
#include "shared/logger.h"
#include "xserver/account_ops.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/compositor_state.h"

#include <algorithm>
#include <cerrno>
#include <map>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <climits>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fbx::xserver {

namespace {

using namespace svc;

using userfiles::homeDir;
using userfiles::readFile;
using userfiles::writeFileAtomic;

// ── Cron ─────────────────────────────────────────────────────────────────────

constexpr const char* kCronName = "com.freebsdx.CronJobs";

// CronJobs runs on dispatcher worker threads; a toggle is read-modify-install
// of the whole crontab, so two at once must not interleave.
std::mutex g_cron_mu;

// The user's crontab text; nullopt when they have none (crontab -l exits 1).
std::optional<std::string> readCrontab() {
    int rc = -1;
    std::string out = spawnArgvCapture({"/usr/bin/crontab", "-l"}, {.exit_code = &rc});
    if (rc != 0) return std::nullopt;
    return out;
}

bool installCrontab(const std::string& text) {
    char path[] = "/tmp/fbx-crontab.XXXXXX";
    int fd = ::mkstemp(path);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    ::close(fd);
    ok = ok && spawnArgvStatus({"/usr/bin/crontab", path}) == 0;
    ::unlink(path);
    return ok;
}

// ── Captures ─────────────────────────────────────────────────────────────────

constexpr const char* kCapturesName = "com.freebsdx.Captures";

void (*g_take_screenshot)() = nullptr;

struct CaptureFile {
    std::string name;
    time_t      mtime   = 0;
    uint64_t    size    = 0;
    uint32_t    type    = 0;   // 0 = screenshot, 1 = recording
};

std::vector<std::string> captureDirs() {
    std::string home = homeDir();
    return {home + "/Pictures/Screenshots", home + "/Videos/Captures"};
}

std::vector<CaptureFile> listCaptures() {
    std::vector<CaptureFile> files;
    auto dirs = captureDirs();
    for (uint32_t type = 0; type < dirs.size(); ++type) {
        std::error_code ec;
        for (const auto& de : std::filesystem::directory_iterator(dirs[type], ec)) {
            std::string name = de.path().filename().string();
            struct stat st{};
            if (name.empty() || name[0] == '.' ||
                ::lstat(de.path().c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            files.push_back({name, st.st_mtime, static_cast<uint64_t>(st.st_size), type});
        }
    }
    std::sort(files.begin(), files.end(),
              [](const CaptureFile& a, const CaptureFile& b) { return a.mtime > b.mtime; });
    return files;
}

// ── Env ──────────────────────────────────────────────────────────────────────

constexpr const char* kEnvName = "com.freebsdx.EnvVars";

// xshell sets these itself for every launched app; an override would be
// silently ignored, so refuse it up front.
bool reservedEnvKey(std::string_view k) {
    return k == "WAYLAND_DISPLAY" || k == "XBUS_SOCKET";
}

std::vector<shared::userenv::Var> readUserEnv() {
    auto text = readFile(shared::userenv::filePath(homeDir()));
    return text ? shared::userenv::parse(*text) : std::vector<shared::userenv::Var>{};
}

bool writeUserEnv(const std::vector<shared::userenv::Var>& vars) {
    std::string path = shared::userenv::filePath(homeDir());
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    return writeFileAtomic(path, shared::userenv::serialize(vars), 0600);
}

struct EnvRow {
    std::string key, value;
    bool        readonly = false;
    uint32_t    id       = 0;
};

// User overrides first (editable), then the inherited environment (read-only,
// sorted), minus keys the user overrides.
std::vector<EnvRow> envRows() {
    std::vector<EnvRow> rows;
    auto user = readUserEnv();
    for (size_t i = 0; i < user.size(); ++i)
        rows.push_back({user[i].key, user[i].value, false, static_cast<uint32_t>(i + 1)});
    std::vector<EnvRow> inherited;
    for (char** e = environ; e && *e; ++e) {
        std::string_view kv(*e);
        size_t eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        std::string_view k = kv.substr(0, eq);
        bool overridden = false;
        for (const auto& u : user) overridden = overridden || u.key == k;
        if (!overridden) inherited.push_back({std::string(k), std::string(kv.substr(eq + 1)), true, 0});
    }
    std::sort(inherited.begin(), inherited.end(),
              [](const EnvRow& a, const EnvRow& b) { return a.key < b.key; });
    for (size_t i = 0; i < inherited.size(); ++i) {
        inherited[i].id = static_cast<uint32_t>(1000 + i);
        rows.push_back(std::move(inherited[i]));
    }
    return rows;
}

// ── Startup items ────────────────────────────────────────────────────────────

struct StartupFile {
    std::string             file;    // basename
    shared::autostart::Entry entry;
};

std::vector<StartupFile> listStartup() {
    std::vector<StartupFile> out;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator(shared::autostart::dirPath(homeDir()), ec)) {
        std::string name = de.path().filename().string();
        struct stat st{};
        if (!shared::autostart::isEntryFile(name) ||
            ::lstat(de.path().c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        StartupFile f{name, {}};
        if (auto text = readFile(de.path().string()); text && shared::autostart::parse(*text, f.entry)) {
            if (f.entry.name.empty()) f.entry.name = name.substr(0, name.size() - 8);
            out.push_back(std::move(f));
        }
    }
    std::sort(out.begin(), out.end(),
              [](const StartupFile& a, const StartupFile& b) { return a.file < b.file; });
    return out;
}

// The entry file for an id, or "" (stale id).
std::string startupPath(uint32_t id) {
    for (const auto& f : listStartup())
        if (shared::autostart::itemId(f.file) == id)
            return shared::autostart::dirPath(homeDir()) + "/" + f.file;
    return {};
}

}  // namespace

// ── CronJobsService ──────────────────────────────────────────────────────────

void CronJobsService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::CronOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListJobs: {
        auto jobs = userdata::parseCrontab(readCrontab().value_or(""));
        auto pg = makePage<shared::CronPage>(readPage(msg), jobs,
            [](shared::CronEntry& e, const userdata::CronJob& j) {
                std::strncpy(e.schedule_, j.schedule.c_str(), sizeof(e.schedule_) - 1);
                std::strncpy(e.command_, j.command.c_str(), sizeof(e.command_) - 1);
                e.job_id_  = j.line;
                e.enabled_ = j.enabled ? 1u : 0u;
            });
        reply(msg, client, kCronName, msg.opcode_, &pg);
        break;
    }
    case O::SetJobEnabled: {
        shared::CronJobToggleRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::lock_guard lk(g_cron_mu);
        bool ok = false;
        std::string updated;
        if (auto text = readCrontab();
            text && userdata::setCronEnabled(*text, req.job_id_, req.enabled_ != 0, updated)) {
            ok = installCrontab(updated);
            if (!ok) {
                LOG_WARN("CronJobsService: crontab install failed");
                svc::tellUser("System", "The timed command wasn't changed", "Your list of them (crontab) couldn't be saved.");
            }
        } else {
            LOG_WARN("CronJobsService: no job at line {}", req.job_id_);
            svc::tellUser("System", "The timed command wasn't changed", "It isn't in your list (crontab) any more.");
        }
        ack(msg, client, kCronName);
        // Broadcast either way so a failed toggle snaps the switch back.
        broadcast<char>(kCronName, static_cast<uint32_t>(O::JobChanged), nullptr);
        if (ok) LOG_INFO("CronJobsService: job {} {}", req.job_id_, req.enabled_ ? "enabled" : "disabled");
        break;
    }
    case O::RunNow: {
        shared::CronRunRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        for (const auto& j : userdata::parseCrontab(readCrontab().value_or(""))) {
            if (j.line != req.job_id_) continue;
            std::string cmd = userdata::cronRunnableCommand(j.command);
            // daemon(8) detaches (and nulls stdio) so a long job never ties
            // up the compositor; the user's own uid, same as cron would.
            int rc = spawnArgvStatus({"/usr/sbin/daemon", "-f", "/bin/sh", "-c", cmd});
            LOG_INFO("CronJobsService: run job {} '{}' ({})", j.line, cmd, rc);
            break;
        }
        ack(msg, client, kCronName);
        break;
    }
    default: break;
    }
}

// ── SshKeysService ───────────────────────────────────────────────────────────

void SshKeysService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::SshKeyOpcode;
    constexpr const char* kName = "com.freebsdx.SshKeys";
    const std::string ssh = homeDir() + "/.ssh";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListKeys: {
        auto keys = userdata::parseAuthorizedKeys(readFile(ssh + "/authorized_keys").value_or(""));
        auto pg = makePage<shared::SshKeyPage>(readPage(msg), keys,
            [](shared::SshKeyEntry& e, const userdata::SshKey& k) {
                std::strncpy(e.comment_, k.comment.c_str(), sizeof(e.comment_) - 1);
                std::strncpy(e.algo_, k.algo.c_str(), sizeof(e.algo_) - 1);
                e.key_id_ = k.line;
            });
        pg.known_hosts_count_ = userdata::countKnownHosts(readFile(ssh + "/known_hosts").value_or(""));
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::RemoveKey: {
        shared::SshKeyRemoveRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const std::string path = ssh + "/authorized_keys";
        bool ok = false;
        std::string updated;
        if (auto text = readFile(path);
            text && userdata::removeAuthorizedKey(*text, req.key_id_, updated)) {
            ok = writeFileAtomic(path, updated, 0600);   // sshd's StrictModes wants 0600
            if (ok) LOG_INFO("SshKeysService: removed key at line {}", req.key_id_);
            else {
                LOG_WARN("SshKeysService: rewriting {} failed", path);
                svc::tellUser("System", "The key wasn't removed", {"{0} couldn't be changed.", path});
            }
        } else {
            LOG_WARN("SshKeysService: no key at line {}", req.key_id_);
            svc::tellUser("System", "The key wasn't removed", "It isn't in the list any more.");
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::KeysChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── CapturesService ──────────────────────────────────────────────────────────

void CapturesService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::CaptureOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListCaptures: {
        auto files = listCaptures();
        auto pg = makePage<shared::CapturePage>(readPage(msg), files,
            [](shared::CaptureEntry& e, const CaptureFile& f) {
                std::strncpy(e.filename_, f.name.c_str(), sizeof(e.filename_) - 1);
                std::tm tm{};
                localtime_r(&f.mtime, &tm);
                std::strftime(e.timestamp_, sizeof(e.timestamp_), "%Y-%m-%d %H:%M", &tm);
                e.type_    = f.type;
                e.size_kb_ = static_cast<uint32_t>((f.size + 1023) / 1024);
            });
        reply(msg, client, kCapturesName, msg.opcode_, &pg);
        break;
    }
    case O::TakeScreenshot: {
        if (g_take_screenshot) g_take_screenshot();
        else LOG_WARN("CapturesService: no screenshot backend");
        ack(msg, client, kCapturesName);
        broadcast<char>(kCapturesName, static_cast<uint32_t>(O::CapturesChanged), nullptr);
        break;
    }
    case O::DeleteCapture: {
        shared::CaptureDeleteRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.filename_[sizeof(req.filename_) - 1] = '\0';
        bool ok = false;
        if (!userdata::safeCaptureName(req.filename_)) {
            LOG_WARN("CapturesService: refusing to delete '{}'", req.filename_);
        } else {
            for (const auto& dir : captureDirs()) {
                std::string path = dir + "/" + req.filename_;
                struct stat st{};
                if (::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
                    ::unlink(path.c_str()) == 0) {
                    LOG_INFO("CapturesService: deleted {}", path);
                    ok = true;
                    break;
                }
            }
            if (!ok) LOG_WARN("CapturesService: '{}' not found", req.filename_);
        }
        ack(msg, client, kCapturesName);
        if (ok) broadcast<char>(kCapturesName, static_cast<uint32_t>(O::CapturesChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── ScreenCaptureService ─────────────────────────────────────────────────────

namespace {

constexpr const char* kScreenCaptureName = "com.freebsdx.ScreenCapture";
constexpr uint32_t    kMaxCaptureDelay = 60;

std::time_t g_capture_due = 0;   // pending delayed capture (0 = none)

shared::ScreenCapturePageFlat capturePage(const std::vector<CaptureFile>& files, uint32_t page) {
    shared::ScreenCapturePageFlat pg{};
    pg.page_  = page;
    pg.total_ = static_cast<uint32_t>(files.size());
    if (page >= files.size()) return pg;
    const auto& f = files[page];
    pg.valid_    = 1;
    pg.has_more_ = page + 1 < files.size() ? 1u : 0u;
    std::string path = captureDirs()[f.type] + "/" + f.name;
    std::strncpy(pg.path_, path.c_str(), sizeof(pg.path_) - 1);
    pg.size_bytes_ = f.size;
    pg.timestamp_  = static_cast<uint32_t>(f.mtime);
    std::ifstream in(path, std::ios::binary);
    char head[24] = {};
    if (in.read(head, sizeof(head)))
        (void)userdata::pngSize(std::string_view(head, sizeof(head)), pg.width_, pg.height_);
    return pg;
}

void takeCaptureNow() {
    if (!g_take_screenshot) { LOG_WARN("ScreenCaptureService: no screenshot backend"); return; }
    g_take_screenshot();                  // (added() once there's a file)
}

// The file `path` names, if it's a regular file directly inside a capture dir.
std::string captureFileFor(const char* path) {
    char real[PATH_MAX];
    if (!::realpath(path, real)) return {};
    std::string r(real);
    size_t slash = r.rfind('/');
    if (slash == std::string::npos || !userdata::safeCaptureName(r.substr(slash + 1))) return {};
    std::string dir = r.substr(0, slash);
    bool in_dir = false;
    for (const auto& d : captureDirs()) {
        char rd[PATH_MAX];
        if (::realpath(d.c_str(), rd) && dir == rd) in_dir = true;
    }
    struct stat st{};
    if (!in_dir || ::lstat(r.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
    return r;
}

}  // namespace

void ScreenCaptureService::poll() noexcept {
    if (g_capture_due != 0 && std::time(nullptr) >= g_capture_due) {
        g_capture_due = 0;
        takeCaptureNow();
    }
}

void ScreenCaptureService::handleMessage(const shared::XBusMessage& msg,
                                         std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ScreenCaptureOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::Capture: {
        shared::ScreenCaptureRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        if (!req.full_screen_) LOG_INFO("ScreenCaptureService: window capture not supported; taking the full screen");
        ack(msg, client, kScreenCaptureName);
        uint32_t delay = std::min(req.delay_secs_, kMaxCaptureDelay);
        if (delay == 0) takeCaptureNow();
        else g_capture_due = std::time(nullptr) + delay;
        break;
    }
    case O::ListCaptures: {
        auto pg = capturePage(listCaptures(), readPage(msg));
        reply(msg, client, kScreenCaptureName, msg.opcode_, &pg);
        break;
    }
    case O::DeleteCapture: {
        shared::ScreenCaptureDeleteRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        std::string file = captureFileFor(req.path_);
        bool ok = !file.empty() && ::unlink(file.c_str()) == 0;
        if (ok) LOG_INFO("ScreenCaptureService: deleted {}", file);
        else    LOG_WARN("ScreenCaptureService: refusing to delete '{}'", req.path_);
        ack(msg, client, kScreenCaptureName);
        if (ok) broadcast<char>(kCapturesName, static_cast<uint32_t>(shared::CaptureOpcode::CapturesChanged), nullptr);
        break;
    }
    default: break;
    }
}

void CapturesService::added() noexcept {
    const auto files = listCaptures();
    if (files.empty()) return;
    auto pg = capturePage(files, 0);      // the newest = the one just taken
    broadcast(kScreenCaptureName, static_cast<uint32_t>(shared::ScreenCaptureOpcode::CaptureAdded), &pg);
    broadcast<char>(kCapturesName, static_cast<uint32_t>(shared::CaptureOpcode::CapturesChanged), nullptr);
}

void CapturesService::setScreenshotHook(void (*take)()) noexcept {
    g_take_screenshot = take;
}

// ── EnvVarsService ───────────────────────────────────────────────────────────

void EnvVarsService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::EnvVarOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListVars: {
        auto rows = envRows();
        auto pg = makePage<shared::EnvVarPage>(readPage(msg), rows,
            [](shared::EnvVarEntry& e, const EnvRow& r) {
                std::strncpy(e.key_, r.key.c_str(), sizeof(e.key_) - 1);
                std::strncpy(e.value_, r.value.c_str(), sizeof(e.value_) - 1);
                e.readonly_ = r.readonly ? 1u : 0u;
                e.entry_id_ = r.id;
            });
        reply(msg, client, kEnvName, msg.opcode_, &pg);
        break;
    }
    case O::SetVar: {
        shared::EnvSetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.key_[sizeof(req.key_) - 1]     = '\0';
        req.value_[sizeof(req.value_) - 1] = '\0';
        bool ok = false;
        auto vars = readUserEnv();
        const auto refused = [](Words why) { svc::tellUser("System", "The variable wasn't set", std::move(why)); };
        if (reservedEnvKey(req.key_)) {
            LOG_WARN("EnvVarsService: {} is set by the shell; not overridable", req.key_);
            refused({"The desktop sets {0} itself.", req.key_});
        } else if (!shared::userenv::set(vars, req.key_, req.value_)) {
            LOG_WARN("EnvVarsService: invalid variable '{}'", std::string_view(req.key_, ::strnlen(req.key_, sizeof(req.key_))));
            refused(shared::userenv::validKey(req.key_) ? "Its value can only be one line."
                                                        : "Its name can have only A to Z, numbers and _, and not begin with a number.");
        } else if (!(ok = writeUserEnv(vars))) {
            LOG_WARN("EnvVarsService: writing the environment file failed");
            refused("Couldn't be saved. Is the disk full?");
        }
        ack(msg, client, kEnvName);
        if (ok) broadcast<char>(kEnvName, static_cast<uint32_t>(O::EnvChanged), nullptr);
        break;
    }
    case O::UnsetVar: {
        shared::EnvUnsetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.key_[sizeof(req.key_) - 1] = '\0';
        auto vars = readUserEnv();
        // Inherited vars aren't in the file, so they can't be unset.
        const bool there = shared::userenv::unset(vars, req.key_);
        bool ok = there && writeUserEnv(vars);
        if (!ok) {
            LOG_WARN("EnvVarsService: '{}' wasn't removed ({})", req.key_, there ? "not saved" : "not a user variable");
            svc::tellUser("System", "The variable wasn't removed", there ? "Couldn't be saved. Is the disk full?" : "It isn't in the list any more.");
        }
        ack(msg, client, kEnvName);
        if (ok) broadcast<char>(kEnvName, static_cast<uint32_t>(O::EnvChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── StartupItemsService ──────────────────────────────────────────────────────

void StartupItemsService::handleMessage(const shared::XBusMessage& msg,
                                        std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::StartupOpcode;
    constexpr const char* kName = "com.freebsdx.StartupItems";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListItems: {
        auto items = listStartup();
        auto pg = makePage<shared::StartupPage>(readPage(msg), items,
            [](shared::StartupEntry& e, const StartupFile& f) {
                std::strncpy(e.name_, f.entry.name.c_str(), sizeof(e.name_) - 1);
                std::string prog = shared::autostart::program(f.entry.exec);
                std::strncpy(e.exec_, prog.c_str(), sizeof(e.exec_) - 1);
                e.item_id_ = shared::autostart::itemId(f.file);
                e.enabled_ = shared::autostart::enabled(f.entry) ? 1u : 0u;
                e.builtin_ = 0;
            });
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::SetEnabled: {
        shared::StartupToggleRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        bool ok = false;
        std::string path = startupPath(req.item_id_), updated;
        if (auto text = path.empty() ? std::nullopt : readFile(path);
            text && shared::autostart::setEnabled(*text, req.enabled_ != 0, updated))
            ok = writeFileAtomic(path, updated, 0644);
        if (!ok) LOG_WARN("StartupItemsService: can't toggle item {}", req.item_id_);
        ack(msg, client, kName);
        // Broadcast either way so a failed toggle snaps the switch back.
        broadcast<char>(kName, static_cast<uint32_t>(O::ItemsChanged), nullptr);
        break;
    }
    case O::RemoveItem: {
        shared::StartupRemoveRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string path = startupPath(req.item_id_);
        bool ok = !path.empty() && ::unlink(path.c_str()) == 0;
        if (ok) LOG_INFO("StartupItemsService: removed {}", path);
        else    LOG_WARN("StartupItemsService: can't remove item {}", req.item_id_);
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::ItemsChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── Downloads / Transfer ─────────────────────────────────────────────────────

namespace {

struct DownloadFile {
    std::string name;
    uint64_t    size  = 0;
    time_t      mtime = 0;
    bool        partial = false;
};

std::vector<DownloadFile> downloadFiles() {
    std::vector<DownloadFile> out;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator(homeDir() + "/Downloads", ec)) {
        std::string name = de.path().filename().string();
        struct stat st{};
        if (name.empty() || name[0] == '.' || ::lstat(de.path().c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        out.push_back({name, static_cast<uint64_t>(st.st_size), st.st_mtime, userdata::isPartialDownload(name)});
    }
    std::sort(out.begin(), out.end(),
              [](const DownloadFile& a, const DownloadFile& b) { return a.mtime > b.mtime; });
    return out;
}

// Bytes/time last seen per partial file, for a growth-rate speed.
std::mutex g_transfer_mu;
std::map<std::string, std::pair<uint64_t, std::chrono::steady_clock::time_point>> g_transfer_seen;

uint32_t speedKbps(const DownloadFile& f) {
    std::lock_guard lk(g_transfer_mu);
    auto now = std::chrono::steady_clock::now();
    auto it = g_transfer_seen.find(f.name);
    uint32_t kbps = 0;
    if (it != g_transfer_seen.end()) {
        double secs = std::chrono::duration<double>(now - it->second.second).count();
        if (secs > 0.2 && f.size >= it->second.first)
            kbps = static_cast<uint32_t>(static_cast<double>(f.size - it->second.first) / 1024.0 / secs);
    }
    g_transfer_seen[f.name] = {f.size, now};
    return kbps;
}

}  // namespace

std::vector<std::string> DownloadsService::finished() noexcept try {
    static std::set<std::string> there, coming;
    static bool first = true;
    std::set<std::string> now_there, now_coming;
    for (const auto& f : downloadFiles()) (f.partial ? now_coming : now_there).insert(f.name);
    // One that was on its way is gone, and a file that's new here is what it became. (A
    // file only put in the folder is no download.)
    size_t ended = static_cast<size_t>(std::ranges::count_if(coming, [&](const std::string& n) { return !now_coming.contains(n); }));
    std::vector<std::string> out;
    if (!first)
        for (const auto& n : now_there) if (ended && !there.contains(n)) { out.push_back(homeDir() + "/Downloads/" + n); --ended; }
    first = false;
    there = std::move(now_there);
    coming = std::move(now_coming);
    return out;
} catch (...) { return {}; }

void DownloadsService::handleMessage(const shared::XBusMessage& msg,
                                     std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::DownloadOpcode;
    constexpr const char* kName = "com.freebsdx.Downloads";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListDownloads: {
        const time_t cleared = static_cast<time_t>(
            std::strtoll(ConfigService::get("downloads.cleared_at", "0").c_str(), nullptr, 10));
        std::vector<DownloadFile> files;
        for (auto& f : downloadFiles())
            if (f.partial || f.mtime > cleared) files.push_back(std::move(f));
        auto pg = makePage<shared::DownloadPage>(readPage(msg), files,
            [](shared::DownloadEntry& e, const DownloadFile& f) {
                e.id_             = userdata::fileId(f.name);
                e.state_          = f.partial ? 0u : 1u;
                e.received_bytes_ = f.size;
                e.total_bytes_    = f.partial ? 0 : f.size;   // a browser's final size is unknown here
                e.speed_kbps_     = f.partial ? speedKbps(f) : 0;
                std::strncpy(e.filename_, f.name.c_str(), sizeof(e.filename_) - 1);
            });
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::ClearCompleted:
        // Hide what's finished now; files are never deleted.
        ConfigService::set("downloads.cleared_at", std::to_string(std::time(nullptr)));
        broadcast<char>(kName, static_cast<uint32_t>(O::DownloadComplete), nullptr);
        break;
    case O::OpenFile:
        LOG_INFO("DownloadsService: OpenFile is handled by the shell (default app via MIME)");
        break;
    default: break;
    }
}

void TransferService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::TransferOpcode;
    constexpr const char* kName = "com.freebsdx.Transfer";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListActive: {
        std::vector<DownloadFile> active;
        for (auto& f : downloadFiles()) if (f.partial) active.push_back(std::move(f));
        uint32_t page = readPage(msg);
        shared::TransferPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(active.size());
        if (page < active.size()) {
            const auto& f = active[page];
            pg.valid_       = 1;
            pg.has_more_    = page + 1 < active.size() ? 1u : 0u;
            std::snprintf(pg.id_, sizeof(pg.id_), "%08x", userdata::fileId(f.name));
            std::strncpy(pg.filename_, f.name.c_str(), sizeof(pg.filename_) - 1);
            pg.bytes_done_  = f.size;
            pg.bytes_total_ = 0;            // unknown: the browser holds it
            pg.speed_kbps_  = speedKbps(f);
            pg.direction_   = 0;            // download
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::CancelTransfer:
        LOG_WARN("TransferService: can't cancel — the download belongs to another program");
        ack(msg, client, kName);
        break;
    default: break;
    }
}

// ── AccountsService (#37) ────────────────────────────────────────────────────

namespace {

constexpr const char* kAccountsName = "com.freebsdx.Accounts";

bool g_accounts_headless = false;
AccountsService::IsPassword g_is_password = nullptr;
void (*g_restart)() = nullptr;

// Where the accounts are: /etc, or (headless tests only) a made-up folder's.
std::string accountsEtc() {
    if (g_accounts_headless)
        if (const char* p = std::getenv("FBX_ACCOUNTS_ETC"); p && p[0] == '/') return p;
    return "/etc";
}
std::string facesDir() {
    if (g_accounts_headless)
        if (const char* p = std::getenv("FBX_FACES_DIR"); p && p[0] == '/') return p;
    return std::string(accounts::kFacesDir);
}

void fillPerson(shared::AccountPerson& e, const accounts::Person& p, const std::vector<std::string>& admins) {
    std::strncpy(e.login_, p.login.c_str(), sizeof(e.login_) - 1);
    std::strncpy(e.full_name_, p.full_name.c_str(), sizeof(e.full_name_) - 1);
    e.admin_ = accounts::isAdmin(p.login, admins) ? 1 : 0;
    struct stat st{};
    e.has_picture_ = ::stat((facesDir() + "/" + p.login).c_str(), &st) == 0 ? 1 : 0;
    e.me_ = p.uid == ::getuid() ? 1 : 0;
}

int32_t broker(std::string_view verb, std::string& arg) {
    const int r = runPrivilegedOp(verb, arg);
    ::explicit_bzero(arg.data(), arg.size());
    return r == kBrokerUnreachable ? -ENOTCONN : r;
}

// The chosen picture, copied where the broker takes it from (a file of the caller's).
int32_t choosePicture(const std::string& from) {
    const std::string to = homeDir() + "/" + std::string(accounts::kPictureIn);
    if (from.empty()) {
        std::string arg = "0";
        const int32_t r = broker(privops::kAccountPicture, arg);
        if (r == 0) ::unlink(to.c_str());
        return r;
    }
    const int fd = ::open(from.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -ENOENT;
    struct stat st{};
    std::string bytes;
    bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 8 &&
              static_cast<size_t>(st.st_size) <= accounts::kPictureMax;
    if (ok) {
        bytes.resize(static_cast<size_t>(st.st_size));
        size_t got = 0;
        while (got < bytes.size()) {
            const ssize_t n = ::read(fd, bytes.data() + got, bytes.size() - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        ok = got == bytes.size();
    }
    ::close(fd);
    if (!ok) return -EINVAL;
    if (!accounts::pictureKind(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size())) return -EFTYPE;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(to).parent_path(), ec);
    ::unlink(to.c_str());                         // (a link put there isn't written through)
    if (!writeFileAtomic(to, bytes, 0600)) return -EIO;
    std::string arg = "1";
    return broker(privops::kAccountPicture, arg);
}

template <size_t N> std::string field(const char (&a)[N]) { return std::string(a, strnlen(a, N)); }

}  // namespace

void AccountsService::init(bool headless) noexcept { g_accounts_headless = headless; }
void AccountsService::onReset(IsPassword right, void (*restart)()) noexcept { g_is_password = right; g_restart = restart; }

void AccountsService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AccountsOpcode;
    const auto all = accounts::readPasswd(readFile(accountsEtc() + "/passwd").value_or(""));
    const auto admins = accounts::admins(readFile(accountsEtc() + "/group").value_or(""), all);
    const auto answer = [&](int32_t r) {
        shared::AccountResult res{};
        res.result_ = r;
        reply(msg, client, kAccountsName, msg.opcode_, &res);
        if (r == 0) broadcast<char>(kAccountsName, static_cast<uint32_t>(O::Changed), nullptr);
    };
    switch (static_cast<O>(msg.opcode_)) {
    case O::Me: {
        shared::AccountPerson me{};
        if (const auto* p = accounts::byUid(all, ::getuid())) fillPerson(me, *p, admins);
        reply(msg, client, kAccountsName, msg.opcode_, &me);
        break;
    }
    case O::People: {
        std::vector<accounts::Person> people;
        for (const auto& p : all) if (accounts::isPerson(p)) people.push_back(p);
        auto pg = makePage<shared::AccountPage>(readPage(msg), people,
            [&](shared::AccountPerson& e, const accounts::Person& p) { fillPerson(e, p, admins); });
        reply(msg, client, kAccountsName, msg.opcode_, &pg);
        break;
    }
    case O::SetPicture: {
        shared::AccountPictureRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        answer(choosePicture(field(r.path_)));
        break;
    }
    case O::SetName: {
        shared::AccountNameRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.full_name_);
        answer(accounts::validFullName(arg) ? broker(privops::kAccountName, arg) : -EINVAL);
        break;
    }
    case O::SetPassword: {
        shared::AccountPasswordRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.current_) + "\n" + field(r.next_);
        ::explicit_bzero(&r, sizeof(r));
        answer(broker(privops::kAccountPassword, arg));
        break;
    }
    case O::DiskPassword: {
        shared::AccountPasswordRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.current_) + "\n" + field(r.next_);
        ::explicit_bzero(&r, sizeof(r));
        if (arg.size() == 1) arg.clear();         // (is there one?)
        const bool fits = privops::validateOp(privops::kDiskPassword, arg);
        shared::AccountResult res{};
        res.result_ = fits ? broker(privops::kDiskPassword, arg) : -EACCES;     // (not one a disk was given here)
        ::explicit_bzero(arg.data(), arg.size());
        reply(msg, client, kAccountsName, msg.opcode_, &res);                   // (no account has changed)
        break;
    }
    case O::ResetSettings: {
        shared::AccountResetRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        const auto where = reset::places();
        const int64_t now = ::time(nullptr);
        shared::AccountResetState st{};
        st.kept_seconds_ = reset::kKeptSeconds;
        if (r.what_ != 0) {
            const auto* me = accounts::byUid(all, ::getuid());
            std::string password = field(r.password_);
            if (r.what_ > 2) st.result_ = -EINVAL;
            else if (!me || !g_is_password || !g_is_password(me->login.c_str(), password.c_str())) {
                ::sleep(2);                                 // (guessing takes long, as for the root broker's)
                st.result_ = -EACCES;
            } else if (!reset::ask(where, r.what_ == 1 ? reset::What::Reset : reset::What::PutBack, now)) st.result_ = -EIO;
            ::explicit_bzero(password.data(), password.size());
        }
        ::explicit_bzero(&r.password_, sizeof(r.password_));
        st.last_ = reset::lastReset(where, now);
        reply(msg, client, kAccountsName, msg.opcode_, &st);
        if (r.what_ != 0 && st.result_ == 0 && g_restart) g_restart();
        break;
    }
    case O::AddPerson: {
        shared::AccountAddRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.login_) + ":" + (r.admin_ ? "1" : "0") + ":" + field(r.full_name_) + "\n" + field(r.password_);
        ::explicit_bzero(&r, sizeof(r));
        answer(broker(privops::kAccountAdd, arg));
        break;
    }
    case O::RemovePerson: {
        shared::AccountRemoveRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.login_) + ":" + (r.delete_files_ ? "1" : "0");
        answer(broker(privops::kAccountRemove, arg));
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
