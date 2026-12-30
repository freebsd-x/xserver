#include "xserver/settings_reset.h"
#include "xserver/user_services.h"
#include "xserver/user_parse.h"
#include "xserver/async_shell.h"
#include "xserver/xbus_reply.h"
#include "xserver/config_service.h"
#include "xserver/user_files.h"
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
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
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
                e.job_id_  = j.id;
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
            LOG_WARN("CronJobsService: no job {:#x}", req.job_id_);
            svc::tellUser("System", "The timed command wasn't changed", "It isn't in your list (crontab) any more.");
        }
        ack(msg, client, kCronName);
        // Broadcast either way so a failed toggle snaps the switch back.
        broadcast<char>(kCronName, static_cast<uint32_t>(O::JobChanged), nullptr);
        if (ok) LOG_INFO("CronJobsService: job {:#x} {}", req.job_id_, req.enabled_ ? "enabled" : "disabled");
        break;
    }
    case O::RunNow: {
        shared::CronRunRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        bool there = false;
        for (const auto& j : userdata::parseCrontab(readCrontab().value_or(""))) {
            if (j.id != req.job_id_) continue;
            there = true;
            std::string cmd = userdata::cronRunnableCommand(j.command);
            // daemon(8) detaches (and nulls stdio) so a long job never ties
            // up the compositor; the user's own uid, same as cron would.
            int rc = spawnArgvStatus({"/usr/sbin/daemon", "-f", "/bin/sh", "-c", cmd});
            LOG_INFO("CronJobsService: run job {} '{}' ({})", j.line, cmd, rc);
            break;
        }
        if (!there) {
            LOG_WARN("CronJobsService: no job {:#x} to run", req.job_id_);
            svc::tellUser("System", "The timed command wasn't started", "It isn't in your list (crontab) any more.");
            broadcast<char>(kCronName, static_cast<uint32_t>(O::JobChanged), nullptr);
        }
        ack(msg, client, kCronName);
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

void CapturesService::added() noexcept {
    const auto files = listCaptures();
    if (files.empty()) return;
    broadcast<char>(kCapturesName, static_cast<uint32_t>(shared::CaptureOpcode::CapturesChanged), nullptr);
}

void CapturesService::setScreenshotHook(void (*take)()) noexcept {
    g_take_screenshot = take;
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
    case O::SharingPassword: {
        shared::AccountPasswordRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.current_) + "\n" + field(r.next_);
        ::explicit_bzero(&r, sizeof(r));
        if (arg.size() == 1) arg.clear();         // (is there one?)
        shared::AccountResult res{};
        res.result_ = privops::validateOp(privops::kAccountSharing, arg) ? broker(privops::kAccountSharing, arg) : -EINVAL;
        ::explicit_bzero(arg.data(), arg.size());
        reply(msg, client, kAccountsName, msg.opcode_, &res);   // (no account has changed)
        break;
    }
    case O::Pin: {
        shared::AccountPasswordRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        std::string arg = field(r.current_) + "\n" + field(r.next_);
        ::explicit_bzero(&r, sizeof(r));
        if (arg.size() == 1) arg.clear();         // (is there one?)
        shared::AccountResult res{};
        res.result_ = privops::validateOp(privops::kAccountPin, arg) ? broker(privops::kAccountPin, arg) : -EINVAL;
        ::explicit_bzero(arg.data(), arg.size());
        reply(msg, client, kAccountsName, msg.opcode_, &res);   // (no account has changed)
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
