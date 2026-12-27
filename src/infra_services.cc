#include "xserver/aside.h"
#include "xserver/wire_string.h"
#include "xserver/infra_services.h"
#include "xserver/infra_parse.h"
#include "xserver/async_shell.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <cerrno>
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace fbx::xserver {

namespace {

using namespace svc;

// Run argv on a detached worker (it may block on the network), then broadcast
// `opcode` on `service` so the shell re-polls. timeout(1) bounds a hung
// mount/umount/podman. One that fails is told: `failed` (nothing if it's empty), and why.
void runInBackground(std::vector<std::string> argv, const char* service, uint32_t opcode, const char* failed = "", const char* why = "") {
    argv.insert(argv.begin(), {"/usr/bin/timeout", "30"});
    aside([argv = std::move(argv), service, opcode, failed, why] {
        int rc = spawnArgvStatus(argv);
        std::string cmd;
        for (size_t i = 2; i < argv.size(); ++i) cmd += (i > 2 ? " " : "") + argv[i];
        if (rc == 0) LOG_INFO("{}: '{}' done", service, cmd);
        else {
            LOG_WARN("{}: '{}' failed (exit {})", service, cmd, rc);
            if (*failed) tellUser("Network", failed, why);
        }
        broadcast<char>(service, opcode, nullptr);
    });
}

void ackStatus(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client,
               const char* service, uint32_t status) {
    reply(msg, client, service, msg.opcode_, &status);
}

// ── Shares ───────────────────────────────────────────────────────────────────

std::vector<infra::Share> currentShares() {
    std::ifstream f("/etc/fstab");
    std::stringstream fstab;
    fstab << f.rdbuf();
    return infra::collectShares(spawnArgvCapture({"mount", "-p", "-t", "nfs,smbfs"}), fstab.str());
}

bool userMountAllowed() {
    int v = 0;
    size_t len = sizeof(v);
    return ::sysctlbyname("vfs.usermount", &v, &len, nullptr, 0) == 0 && v == 1;
}

// "~/x" → $HOME/x; then it must be an existing directory the user owns (what
// vfs.usermount requires). Returns the resolved path, or "".
std::string ownedMountpoint(std::string mp) {
    if (mp.rfind("~/", 0) == 0)
        if (const char* home = std::getenv("HOME")) mp = home + mp.substr(1);
    if (mp.empty() || mp[0] != '/') return {};
    char real[PATH_MAX];
    if (!::realpath(mp.c_str(), real)) return {};
    struct stat st{};
    if (::stat(real, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) return {};
    return real;
}

uint32_t startMount(const shared::NetworkShareMountRequest& r) {
    std::string host = wireString(r.host_), share = wireString(r.share_), user = wireString(r.user_);
    if (r.protocol_ == infra::kSmb && !share.empty() && share[0] != '/') share = "/" + share;
    if (!infra::validHost(host) || !infra::validSharePath(share) || !infra::validUser(user) ||
        r.protocol_ > infra::kNfs)
        return EINVAL;
    if (r.protocol_ == infra::kSmb && r.password_[0]) {
        LOG_WARN("NetworkShareService: SMB passwords go in ~/.nsmbrc (mount_smbfs -N), not the form");
        return ENOTSUP;
    }
    if (!userMountAllowed()) {
        LOG_WARN("NetworkShareService: mounting as a user needs vfs.usermount=1");
        return EPERM;
    }
    std::string mp = ownedMountpoint(r.mountpoint_);
    if (mp.empty()) return ENOTDIR;
    std::vector<std::string> argv;
    if (r.protocol_ == infra::kNfs)
        argv = {"/sbin/mount_nfs", "-o", "noresvport,nosuid,soft,retrycnt=1", host + ":" + share, mp};
    else
        argv = {"/usr/sbin/mount_smbfs", "-N", "//" + (user.empty() ? "GUEST" : user) + "@" + host + share, mp};
    LOG_INFO("NetworkShareService: mounting {} on {}", argv[argv.size() - 2], mp);
    runInBackground(std::move(argv), "com.freebsdx.NetworkShare",
                    static_cast<uint32_t>(shared::NetworkShareMountOpcode::ShareChanged),
                    "The folder isn't connected", "The other computer didn't answer, or refused. Check the names, and that it shares the folder.");
    return 0;
}

uint32_t startUnmount(uint32_t share_id) {
    for (const auto& s : currentShares()) {
        if (!s.mounted || infra::shareId(s.mountpoint) != share_id) continue;
        runInBackground({"/sbin/umount", s.mountpoint}, "com.freebsdx.NetworkShare",
                        static_cast<uint32_t>(shared::NetworkShareMountOpcode::ShareChanged),
                        "The folder is still connected", "Something still uses it. Close what's open in it, then try again.");
        return 0;
    }
    return ENOENT;
}

const char* whyNotMounted(uint32_t why) {
    switch (why) {
    case ENOTSUP: return "A password can't be used from here. Put it in the file .nsmbrc in your home folder.";
    case EPERM:   return "FreeBSD lets only root do it. An administrator can allow it, by setting vfs.usermount to 1.";
    case ENOTDIR: return "The folder to show it in must be there already, and be yours.";
    default:      return "Check the names of the computer, the folder and the user.";
    }
}

}  // namespace

// ── NetworkShareService ──────────────────────────────────────────────────────

void NetworkShareService::handleMessage(const shared::XBusMessage& msg,
                                        std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::NetworkShareMountOpcode;
    constexpr const char* kName = "com.freebsdx.NetworkShare";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListShares: {
        // One share per page (NetworkShareMountPage has no entries_ array).
        auto shares = currentShares();
        uint32_t page = readPage(msg);
        shared::NetworkShareMountPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(shares.size());
        if (page < shares.size()) {
            const auto& s = shares[page];
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < shares.size() ? 1u : 0u;
            pg.share_id_ = infra::shareId(s.mountpoint);
            pg.protocol_ = s.protocol;
            pg.mounted_  = s.mounted ? 1u : 0u;
            std::string host = s.protocol == infra::kNfs ? s.host + ":" : "//" + s.host;
            std::strncpy(pg.host_, host.c_str(), sizeof(pg.host_) - 1);
            std::strncpy(pg.share_, s.share.c_str(), sizeof(pg.share_) - 1);
            std::strncpy(pg.mountpoint_, s.mountpoint.c_str(), sizeof(pg.mountpoint_) - 1);
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::Mount: {
        shared::NetworkShareMountRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.host_[sizeof(req.host_) - 1] = '\0';
        req.share_[sizeof(req.share_) - 1] = '\0';
        req.mountpoint_[sizeof(req.mountpoint_) - 1] = '\0';
        req.user_[sizeof(req.user_) - 1] = '\0';
        req.password_[sizeof(req.password_) - 1] = '\0';
        uint32_t st = startMount(req);
        std::memset(req.password_, 0, sizeof(req.password_));
        if (st) {
            LOG_WARN("NetworkShareService: mount refused ({})", std::strerror(static_cast<int>(st)));
            tellUser("Network", "The folder isn't connected", whyNotMounted(st));
        }
        ackStatus(msg, client, kName, st);
        break;
    }
    case O::Unmount: {
        shared::NetworkShareRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t st = startUnmount(req.share_id_);
        if (st) LOG_WARN("NetworkShareService: no mounted share {:#x}", req.share_id_);
        ackStatus(msg, client, kName, st);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
