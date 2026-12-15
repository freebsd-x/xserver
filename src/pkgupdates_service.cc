#include "xserver/pkgupdates_service.h"
#include "xserver/desktop_update.h"
#include "xserver/pkg_parse.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/async_shell.h"
#include "shared/logger.h"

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

shared::DesktopUpdateState failed(const char* why) noexcept {
    shared::DesktopUpdateState st{};
    st.state_ = shared::DesktopUpdate::Failed;
    st.when_ = ::time(nullptr);
    desktopupdate::copy(st.note_, sizeof(st.note_), why);
    return st;
}

shared::DesktopUpdateState desktopState() noexcept {
    std::ifstream f("/var/run/freebsdx-update");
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
    const int rc = runPrivilegedOp(verb, "1");
    if (rc == kBrokerUnreachable) return failed("The system service (xsessiond) isn't running.");
    if (rc == -EINVAL) return failed("The system service is an older version. Restart the computer, then try again.");
    if (rc != 0 && rc != -EBUSY) return failed("The updater couldn't be started. Install FreeBSD-X from its package.");
    if (!following.exchange(true))
        std::thread([] {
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
        }).detach();
    auto st = desktopState();
    st.state_ = doing;
    return st;
}
}  // namespace

void PkgUpdatesService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::PkgOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListUpdates: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        auto ups = pkg::parseUpgrades(runPkgUpgrade());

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
    case O::InstallDesktop: {   // (the service is the shell's alone)
        const auto op = static_cast<O>(msg.opcode_);
        const auto st = op == O::CheckNow       ? start(privops::kUpdateCheck, shared::DesktopUpdate::Checking)
                      : op == O::InstallDesktop ? start(privops::kUpdateInstall, shared::DesktopUpdate::Installing)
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
