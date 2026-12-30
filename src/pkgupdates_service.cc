#include "xserver/at_work.h"
#include "xserver/aside.h"
#include "xserver/pkgupdates_service.h"
#include "xserver/desktop_update.h"
#include "xserver/media_ops.h"
#include "xserver/pkg_parse.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/async_shell.h"
#include "shared/logger.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <thread>
#include <vector>

namespace fbx::xserver {
void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
// posix_spawn, not popen (see async_shell.h — popen deadlocks the forked child on a
// libc stdio lock in the multithreaded compositor).
std::string runPkgUpgrade() {
    // Can take a while (may consult the repo catalogue) and handlers run on
    // the compositor thread: answer from the last result, refresh in the
    // background (capped at 30 s).
    return g_asyncShell.get({"pkg", "upgrade", "-n"}, 30);
}

// How old pkg's list of versions is: the newest of its repositories' files.
int64_t listTime() noexcept {
    int64_t newest = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator repo("/var/db/pkg/repos", ec), end; !ec && repo != end; repo.increment(ec))
        for (const char* f : {"/db", "/data", "/meta"}) {
            struct stat st{};
            if (::stat((repo->path().string() + f).c_str(), &st) == 0) newest = std::max<int64_t>(newest, st.st_mtime);
        }
    return newest;
}

const int64_t g_started = ::time(nullptr);   // this desktop

// (Tests: a made-up updater, its status and its log.)
const char* or_(const char* env, const char* usual) noexcept { const char* v = std::getenv(env); return v && *v == '/' ? v : usual; }

// May this person install updates at all? (As xsessiond asks: in the group wheel.)
bool administrator() noexcept {
    gid_t groups[64];
    const int n = ::getgroups(64, groups);
    return ::geteuid() == 0 || std::find(groups, groups + std::max(n, 0), gid_t{0}) != groups + std::max(n, 0);
}

shared::DesktopUpdateState failed(const char* why) noexcept {
    shared::DesktopUpdateState st{};
    st.state_ = shared::DesktopUpdate::Failed;
    st.when_ = ::time(nullptr);
    desktopupdate::copy(st.note_, sizeof(st.note_), why);
    return st;
}

shared::DesktopUpdateState desktopState() noexcept {
    std::ifstream f(or_("FBX_UPDATE_STATUS", "/var/run/freebsdx-update"));
    const std::string text{std::istreambuf_iterator<char>(f), {}};
    auto s = desktopupdate::parse(text, g_started);
    // Says it's busy, and is gone: it was stopped halfway.
    if (desktopupdate::busy(s.state.state_) && s.pid > 0 && ::kill(static_cast<pid_t>(s.pid), 0) != 0 && errno == ESRCH) {
        auto st = failed("The last update was interrupted. Try again.");
        std::memcpy(st.installed_, s.state.installed_, sizeof(st.installed_));
        return st;
    }
    return s.state;
}

void broadcast(shared::PkgOpcode op, const void* payload, size_t n) noexcept {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    std::strncpy(m.service_name_, "com.freebsdx.PkgUpdates", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    if (n) std::memcpy(m.payload_, payload, n);
    BroadcastXBusMessage(m);
}

// Asks the root daemon, and tells everyone as it goes on.
shared::DesktopUpdateState start(const char* verb, shared::DesktopUpdate doing) noexcept {
    static std::atomic<bool> following{false};
    const std::string made_up = or_("FBX_UPDATE_HELPER", "");
    if (!made_up.empty()) aside([made_up, doing] { (void)spawnArgvStatus({made_up, doing == shared::DesktopUpdate::Installing ? "install" : "check"}); });
    const int rc = made_up.empty() ? runPrivilegedOp(verb, "1") : 0;
    if (rc == kBrokerUnreachable) return failed("The system service (xsessiond) isn't running.");
    if (rc == -EINVAL) return failed("The system service is an older version. Restart the computer, then try again.");
    if (rc != 0 && rc != -EBUSY) return failed("The updater couldn't be started. Install FreeBSD-X from its package.");
    if (!following.exchange(true))
        aside([] {
            const AtWork at_work;
            shared::DesktopUpdateState last{};
            const int64_t began = ::time(nullptr);
            for (int second = 0; second < 3600; ++second) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                const auto st = desktopState();
                if (st.when_ < began - 1 && second < 15) continue;   // the last one's answer still
                if (std::memcmp(&st, &last, sizeof(st)) != 0) broadcast(shared::PkgOpcode::DesktopChanged, &st, sizeof(st));
                last = st;
                if (!desktopupdate::busy(st.state_)) break;
            }
            following = false;
            broadcast(shared::PkgOpcode::UpdatesChanged, nullptr, 0);
        });
    auto st = desktopState();
    st.state_ = doing;
    return st;
}

// The shell asks every hour; once a day it's done. The updater's log is written at each
// look, whoever asked, and outlives a restart of the computer.
shared::DesktopUpdateState lookDaily() noexcept {
    const auto st = desktopState();
    struct stat log{};
    const int64_t looked = ::stat(or_("FBX_UPDATE_LOG", "/var/log/freebsdx-update.log"), &log) == 0 ? log.st_mtime : 0;
    if (!administrator() || ::access("/etc/freebsdx-live", F_OK) == 0 || ::access("/etc/freebsdx-recovery", F_OK) == 0) return st;
    if (!desktopupdate::lookDue(::time(nullptr), looked, st)) return st;
    return start(privops::kUpdateCheck, shared::DesktopUpdate::Checking);
}
}  // namespace

int shareHelper(bool install, std::string& why) {
    static std::atomic<int64_t> began{0};                   // when it was last asked for, 0 never
    static std::atomic<long> before{0};                     // whose words were there then (each run's its own process)
    const auto state = [] {
        std::ifstream f(or_("FBX_SHARES_STATUS", "/var/run/freebsdx-shares"));
        auto s = desktopupdate::parse(std::string{std::istreambuf_iterator<char>(f), {}}, 0);
        if (desktopupdate::busy(s.state.state_) && s.pid > 0 && ::kill(static_cast<pid_t>(s.pid), 0) != 0 && errno == ESRCH) {
            s.state.state_ = shared::DesktopUpdate::Failed;
            desktopupdate::copy(s.state.note_, sizeof(s.state.note_), "It was interrupted. Try again.");
        }
        return s;
    };
    // (Its program is there a little before pkg has finished.)
    const auto here = [](const desktopupdate::Status& s) { return mediaops::canOpenShares() && !desktopupdate::busy(s.state.state_); };
    const auto was = state();
    if (here(was)) return 0;
    if (install && !desktopupdate::busy(was.state.state_)) {
        if (!administrator()) { why = "Only an administrator can install it."; return ECANCELED; }
        const std::string made_up = or_("FBX_SHARES_HELPER", "");
        before = was.pid;
        began = ::time(nullptr);
        if (!made_up.empty()) aside([made_up] { (void)spawnArgvStatus({made_up, "shares"}); });
        const int rc = made_up.empty() ? runPrivilegedOp(privops::kSharesInstall, "1") : 0;
        if (rc != 0) began = 0;
        why = rc == 0 ? ""
            : rc == kBrokerUnreachable ? "The system service (xsessiond) isn't running."
            : rc == -EINVAL ? "The system service is an older version. Restart the computer, then try again."
            : rc == -EBUSY ? "An update is being installed. Try again when it has finished."
            : rc == -ENEEDAUTH ? "Only an administrator can install it."
            : "The updater couldn't be started. Install FreeBSD-X from its package.";
        return rc == 0 ? EINPROGRESS : ECANCELED;
    }
    for (int tenth = 0;; ++tenth) {
        const auto now = state();
        if (here(now)) return 0;
        const auto& st = now.state;
        const int64_t asked = began;
        const bool last = asked && now.pid == before;       // (what's said is of the time before)
        if (!desktopupdate::busy(st.state_) && !(last && ::time(nullptr) - asked < 15)) {
            if (!asked || last) { why = "It was interrupted. Try again."; return ENOENT; }
            why.assign(st.note_, ::strnlen(st.note_, sizeof(st.note_)));
            if (why.empty()) why = "It was installed, but isn't where the desktop looks for it.";
            return ECANCELED;
        }
        if (tenth >= 15) return EINPROGRESS;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void PkgUpdatesService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::PkgOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListUpdates: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        auto ups = pkg::others(pkg::parseUpgrades(runPkgUpgrade()));

        shared::PkgUpdatePage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(ups.size());
        uint32_t start = page * 2, n = 0;
        for (; n < 2 && start + n < ups.size(); ++n) {
            const pkg::Upgrade& u = ups[start + n];
            shared::PkgUpdateEntry& e = pg.entries_[n];
            std::strncpy(e.name_,    u.name.c_str(),    sizeof(e.name_) - 1);
            std::strncpy(e.old_ver_, u.old_ver.c_str(), sizeof(e.old_ver_) - 1);
            std::strncpy(e.new_ver_, u.new_ver.c_str(), sizeof(e.new_ver_) - 1);
        }
        pg.count_    = n;
        pg.has_more_ = (start + n < ups.size()) ? 1u : 0u;
        pg.list_time_ = listTime();

        shared::XBusMessage reply{};
        reply.transaction_id_ = msg.transaction_id_;
        std::strncpy(reply.service_name_, "com.freebsdx.PkgUpdates",
                     sizeof(reply.service_name_) - 1);
        reply.opcode_ = static_cast<uint32_t>(O::ListUpdates);
        std::memcpy(reply.payload_, &pg, sizeof(pg));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    case O::GetDesktop:
    case O::CheckNow:
    case O::LookDaily:
    case O::InstallDesktop: {   // (the service is the shell's alone)
        const auto op = static_cast<O>(msg.opcode_);
        const auto st = op == O::CheckNow       ? start(privops::kUpdateCheck, shared::DesktopUpdate::Checking)
                      : op == O::InstallDesktop ? start(privops::kUpdateInstall, shared::DesktopUpdate::Installing)
                      : op == O::LookDaily      ? lookDaily()
                                                : desktopState();
        shared::XBusMessage reply{};
        reply.transaction_id_ = msg.transaction_id_;
        std::strncpy(reply.service_name_, "com.freebsdx.PkgUpdates", sizeof(reply.service_name_) - 1);
        reply.opcode_ = msg.opcode_;
        std::memcpy(reply.payload_, &st, sizeof(st));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
