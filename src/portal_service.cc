#include "xserver/aside.h"
#include "xserver/portal_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/shell_util.h"
#include "xserver/async_shell.h"
#include "xserver/path_policy.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include <sys/param.h>
#include <sys/mount.h>
#include <cerrno>
#include <climits>
#include <thread>
#include <sstream>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <ctime>
#include <string>

namespace fbx::xserver {

bool PortalService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Portal") != 0) return false;

    if (msg.opcode_ == static_cast<uint32_t>(shared::PortalOpcode::ListDir)) {
        handleListDir(client, msg);
        return true;
    }

    if (msg.opcode_ == static_cast<uint32_t>(shared::PortalOpcode::ZfsRollback)) {
        handleZfsRollback(client, msg);
        return true;
    }

    if (msg.opcode_ == static_cast<uint32_t>(shared::PortalOpcode::ZfsSnapshot)) {
        handleZfsSnapshot(client, msg);
        return true;
    }

    return false;
}

// The home folder in its dataset's snapshots, and the list of those: the same files as
// under $HOME, as they were. `path` resolved, or "".
static std::string inSnapshots(const char* path) {
    const char* home = std::getenv("HOME");
    char real_home[PATH_MAX];
    struct statfs fs{};
    if (!home || !::realpath(home, real_home) || ::statfs(real_home, &fs) != 0 || std::strcmp(fs.f_fstypename, "zfs") != 0) return {};
    const std::string on = std::strcmp(fs.f_mntonname, "/") == 0 ? "" : fs.f_mntonname;
    const std::string list = on + "/.zfs/snapshot", mine = std::string(real_home).substr(on.size());
    const std::string real = pathpolicy::resolveWithin(path, {list.c_str()});
    if (real.empty() || real == list) return real;
    const size_t end = real.find('/', list.size() + 1);        // …/snapshot/<its name>/…
    return end != std::string::npos && pathpolicy::inside(real.substr(end), mine) ? real : std::string{};
}

void PortalService::handleListDir(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    shared::DirListRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    req.path_[sizeof(req.path_) - 1] = '\0';

    std::string dir = pathpolicy::resolveWithin(req.path_, {std::getenv("HOME"), "/tmp"});
    if (dir.empty()) dir = inSnapshots(req.path_);
    const bool allowed = !dir.empty();

    shared::XBusMessage response = msg;
    shared::DirListing listing{};

    if (!allowed) {
        std::cerr << "[PortalService] ListDir DENIED: " << req.path_ << "\n";
        std::memcpy(response.payload_, &listing, sizeof(listing));
        (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        return;
    }

    // Collect all entries (dirs first, then files, both alphabetical)
    struct RawEntry { std::string name; bool is_dir; };
    std::vector<RawEntry> all;
    DIR* dp = opendir(dir.c_str());
    if (dp) {
        struct dirent* de;
        while ((de = readdir(dp)) != nullptr) {
            if (de->d_name[0] == '.') continue; // skip hidden + . and ..
            bool is_dir = (de->d_type == DT_DIR);
            if (de->d_type == DT_UNKNOWN) {
                // Fall back to stat for filesystems that don't populate d_type
                std::string full = dir + "/" + de->d_name;
                struct stat st{};
                if (stat(full.c_str(), &st) == 0) is_dir = S_ISDIR(st.st_mode);
            }
            all.push_back({de->d_name, is_dir});
        }
        closedir(dp);
    }
    std::sort(all.begin(), all.end(), [](const RawEntry& a, const RawEntry& b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir; // dirs first
        return a.name < b.name;
    });

    constexpr uint32_t kPageSize = 4;
    uint32_t total = static_cast<uint32_t>(all.size());
    uint32_t page  = req.page_;
    uint32_t start = page * kPageSize;
    uint32_t count = (start < total) ? std::min(kPageSize, total - start) : 0u;

    listing.entry_count_ = count;
    listing.total_count_ = total;
    listing.page_        = page;
    listing.has_more_    = ((start + count) < total) ? 1u : 0u;

    for (uint32_t i = 0; i < count; ++i) {
        const auto& e = all[start + i];
        std::strncpy(listing.entries_[i].name_, e.name.c_str(), sizeof(listing.entries_[i].name_) - 1);
        listing.entries_[i].is_dir_ = e.is_dir ? 1u : 0u;
    }

    std::memcpy(response.payload_, &listing, sizeof(listing));
    (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
    std::cout << "[PortalService] ListDir " << req.path_ << " page=" << page
              << " count=" << count << "/" << total << "\n";
}

// ── ZFS helpers ──────────────────────────────────────────────────────────────

static void sendZfsResponse(std::shared_ptr<fbx::xserver::IpcSocket> client,
                             const fbx::shared::XBusMessage& msg,
                             bool success, const std::string& message) {
    fbx::shared::XBusMessage response = msg;
    fbx::shared::ZfsActionResponse resp{};
    resp.success_ = success ? 1u : 0u;
    std::strncpy(resp.message_, message.c_str(), sizeof(resp.message_) - 1);
    std::memcpy(response.payload_, &resp, sizeof(resp));
    (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
}

void PortalService::handleZfsRollback(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    // Not offered: it would take everything in the dataset back, under the running
    // desktop. What's wanted from a snapshot can be opened in it.
    sendZfsResponse(client, msg, false, "Open the snapshot and copy what you need from it.");
}

void PortalService::handleZfsSnapshot(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    // The root daemon's: of the home folder's dataset, whatever was asked.
    aside([client, msg]() {
        try {
            const int rc = runPrivilegedOp(privops::kZfsSnapshot, "1");
            std::cout << "[PortalService] ZfsSnapshot: " << rc << "\n" << std::flush;
            sendZfsResponse(client, msg, rc == 0,
                rc == 0 ? "Snapshot taken."
                : rc == -EFTYPE ? "Your home folder isn't on ZFS, so it has no snapshots."
                : rc == -EINVAL ? "Restart the computer first, to finish the last update."   // an older xsessiond
                : rc == -EAGAIN ? "The system is busy with something else. Try again in a moment."
                : rc == kBrokerUnreachable ? "The system service (xsessiond) isn't running."
                : "The snapshot couldn't be taken.");
        } catch (...) {}
    });
}

} // namespace fbx::xserver
