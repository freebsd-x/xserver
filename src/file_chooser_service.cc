#include "xserver/file_chooser_service.h"
#include "shared/protocol.h"
#include "shared/personal_data.h"
#include "shared/logger.h"
#include <cerrno>
#include <cstring>
#include <algorithm>
#include <string>
#include <fcntl.h>
#include <unistd.h>
#include <sys/capsicum.h>
#include <sys/stat.h>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage&);   // xbus_dispatcher.cc

// Static member definitions
std::mutex                              FileChooserService::mutex_;
std::vector<FileChooserService::PendingRequest> FileChooserService::pending_;
uint32_t                                FileChooserService::next_id_{1};
std::vector<FileChooserService::Picked> FileChooserService::picked_;

void FileChooserService::init() noexcept {
    LOG_INFO("FileChooserService: ready (com.freebsdx.FileChooser)");
}

// Open what the user picked for the app that asked. O_NONBLOCK: a FIFO must not
// hang the compositor on open — and only a regular file is handed over anyway. No
// O_TRUNC: the app replaces the contents when it has them, so a save that never
// happens can't empty the file. The rights are limited to what the job needs.
UniqueFd FileChooserService::openPicked(const char* path, bool save, std::string& error) noexcept {
    int fd = ::open(path, (save ? O_WRONLY | O_CREAT : O_RDWR) | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd < 0 && !save && (errno == EACCES || errno == EROFS || errno == EPERM))
        fd = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { error = std::strerror(errno); return {}; }
    UniqueFd owned(fd);
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { error = "Not a regular file"; return {}; }
    (void)::fcntl(fd, F_SETFL, 0);
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_READ, CAP_WRITE, CAP_SEEK, CAP_FSTAT, CAP_FTRUNCATE, CAP_FSYNC, CAP_FCNTL);
    if (::cap_rights_limit(fd, &rights) != 0) { error = std::strerror(errno); return {}; }
    return owned;
}

static void sendResponse(IpcSocket& to, uint32_t tid, const shared::FileChooserResponse& resp, int fd = -1) noexcept {
    shared::XBusMessage reply{};
    reply.transaction_id_ = tid;
    std::strncpy(reply.service_name_, "com.freebsdx.FileChooser", sizeof(reply.service_name_) - 1);
    reply.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Response);
    std::memcpy(reply.payload_, &resp, sizeof(resp));
    (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)}, false, fd);
}

void FileChooserService::requestOpen(
        uint32_t opcode, uint32_t tid,
        const shared::FileChooserRequest& req,
        std::shared_ptr<IpcSocket> client) noexcept
{
    using O = shared::FileChooserOpcode;

    bool multi    = (opcode == static_cast<uint32_t>(O::OpenFiles) || opcode == static_cast<uint32_t>(O::OpenFds));
    bool save     = (opcode == static_cast<uint32_t>(O::SaveFile) || opcode == static_cast<uint32_t>(O::SaveFd));
    bool wants_fd = (opcode == static_cast<uint32_t>(O::OpenFd)   || opcode == static_cast<uint32_t>(O::SaveFd) ||
                     opcode == static_cast<uint32_t>(O::OpenFds));

    uint32_t id;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        id = next_id_++;
        pending_.push_back({id, std::weak_ptr<IpcSocket>(client), multi, save, wants_fd, tid});
    }

    // The request (with its assigned id) goes to the shell, not to every app.
    shared::FileChooserRequest show_req = req;
    show_req.opcode_      = static_cast<uint32_t>(O::Show);
    show_req.request_id_  = id;
    show_req.multi_select_ = multi ? 1u : 0u;
    show_req.save_mode_    = save  ? 1u : 0u;

    shared::XBusMessage show{};
    std::strncpy(show.service_name_, "com.freebsdx.FileChooser",
                 sizeof(show.service_name_) - 1);
    show.opcode_ = static_cast<uint32_t>(O::Show);
    std::memcpy(show.payload_, &show_req, sizeof(show_req));
    const bool shown = SendToShell(show);
    if (shown) keep(id, show_req);

    shared::FileChooserResponse ack{};
    ack.opcode_      = static_cast<uint32_t>(O::Response);
    ack.request_id_  = id;
    if (!shown && wants_fd) {   // nobody to ask: say so rather than wait forever
        {
            std::lock_guard<std::mutex> lk(mutex_);
            std::erase_if(pending_, [id](const PendingRequest& p) { return p.id == id; });
        }
        std::strncpy(ack.path_, "No file picker is available", sizeof(ack.path_) - 1);
        sendResponse(*client, tid, ack);
        return;
    }
    // Path requests get an immediate ack: it carries the assigned request_id so
    // the app can match the eventual Response. count_ 0, path_ empty = "pending".
    if (!wants_fd) sendResponse(*client, tid, ack);

    LOG_INFO("FileChooserService: request {} queued (save={}, multi={}, fd={})", id, save, multi, wants_fd);
}

bool FileChooserService::askShell(const std::string& title, const std::string& start, bool folder, std::shared_ptr<IpcSocket> client,
                                  std::function<void(bool, const std::string&)> done) noexcept {
    uint32_t id;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        id = next_id_++;
        pending_.push_back({id, std::weak_ptr<IpcSocket>(client), false, !folder, false, 0, std::move(done)});
    }
    shared::FileChooserRequest req{};
    req.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Show);
    req.request_id_ = id;
    req.save_mode_ = folder ? 0u : 1u;
    shared::personal::put(req.title_, title);
    if (folder) std::strncpy(req.filter_mime_, shared::kPickFolder, sizeof(req.filter_mime_) - 1);
    shared::personal::put(req.initial_path_, shared::personal::cutSaveStart(start, sizeof(req.initial_path_) - 1));
    shared::XBusMessage show{};
    std::strncpy(show.service_name_, "com.freebsdx.FileChooser", sizeof(show.service_name_) - 1);
    show.opcode_ = req.opcode_;
    std::memcpy(show.payload_, &req, sizeof(req));
    if (SendToShell(show)) { keep(id, req); return true; }
    std::lock_guard<std::mutex> lk(mutex_);
    std::erase_if(pending_, [id](const PendingRequest& p) { return p.id == id; });
    return false;
}

void FileChooserService::keep(uint32_t id, const shared::FileChooserRequest& req) noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& p : pending_) if (p.id == id) p.shown = req;
}

void FileChooserService::askAgain() noexcept {
    shared::FileChooserRequest req{};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        std::erase_if(pending_, [](const PendingRequest& p) { return p.requester.expired(); });
        // (The shell has one picker: the last asked for was the one shown.)
        if (pending_.empty() || pending_.back().shown.request_id_ == 0) return;
        req = pending_.back().shown;
        pending_.back().away = false;       // (it shows it, and is told again if it's not to)
    }
    shared::XBusMessage show{};
    std::strncpy(show.service_name_, "com.freebsdx.FileChooser", sizeof(show.service_name_) - 1);
    show.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Show);
    std::memcpy(show.payload_, &req, sizeof(req));
    if (SendToShell(show)) LOG_INFO("FileChooserService: request {} shown again", req.request_id_);
}

void FileChooserService::windowsNow(uint32_t top, const std::shared_ptr<IpcSocket>& owner,
                                    const std::function<bool(const std::shared_ptr<IpcSocket>&)>& has_window) noexcept {
    using Now = shared::FileChooserAside::Now;
    shared::FileChooserAside a{};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        // (The shell has one picker: the last asked for.)
        if (pending_.empty() || pending_.back().shown.request_id_ == 0) return;
        PendingRequest& p = pending_.back();
        a.request_id_ = p.id;
        if (const auto asker = p.requester.lock(); !asker) {
            a.now_ = Now::Gone;
            pending_.pop_back();
        } else {
            if (!p.asked_over) p.asked_over = top;
            const bool its_own = owner == asker;
            if (its_own || top != *p.asked_over) p.asked_over = UINT32_MAX;      // (no window has that number)
            const bool away = !its_own && top != *p.asked_over && has_window(asker);
            if (away == p.away) return;
            p.away = away;
            a.now_ = away ? Now::Away : Now::Back;
        }
    }
    shared::XBusMessage m{};
    std::strncpy(m.service_name_, "com.freebsdx.FileChooser", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Aside);
    std::memcpy(m.payload_, &a, sizeof(a));
    (void)SendToShell(m);
}

void FileChooserService::askForFolder(const std::string& title, const std::string& start, std::shared_ptr<IpcSocket> client,
                                      std::function<void(bool, const std::string&)> done) noexcept {
    if (!askShell(title, start, true, std::move(client), done)) done(false, "No file picker is available");
}

bool FileChooserService::askToSave(const std::string& title, const std::string& start, std::shared_ptr<IpcSocket> client,
                                   std::function<void(bool, const std::string&)> done) noexcept {
    return askShell(title, start, false, std::move(client), std::move(done));
}

void FileChooserService::handleRespond(
        const shared::FileChooserResponse& resp) noexcept
{
    PendingRequest req{};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::find_if(pending_.begin(), pending_.end(),
                               [&](const PendingRequest& p){ return p.id == resp.request_id_; });
        if (it == pending_.end()) return;   // already answered, or never asked
        if (it->multi_select && it->wants_fd && !resp.cancelled_) {   // one of several: until they're all here
            const uint32_t all = std::clamp(resp.count_, 1u, shared::kMaxPicked);
            it->several.emplace_back(resp.path_, strnlen(resp.path_, sizeof(resp.path_)));
            if (it->several.size() < all) return;
        }
        req = *it;
        pending_.erase(it);
    }
    auto client = req.requester.lock();
    if (!client) return;                    // the app has gone: open nothing

    shared::FileChooserResponse out = resp;
    out.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Response);
    out.path_[sizeof(out.path_) - 1] = '\0';

    if (req.done) {
        req.done(!resp.cancelled_, resp.cancelled_ ? "" : out.path_);
        return;
    }
    if (resp.cancelled_) {
        LOG_INFO("FileChooserService: request {} cancelled", resp.request_id_);
        sendResponse(*client, req.wants_fd ? req.tid : 0, out);
        return;
    }
    if (!req.several.empty()) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            std::erase_if(picked_, [](const Picked& p) { return p.requester.expired(); });
            picked_.push_back({resp.request_id_, req.requester, std::move(req.several)});
        }
        handOver(resp.request_id_, req.tid, client);
        return;
    }
    if (!req.wants_fd) {
        LOG_INFO("FileChooserService: request {} resolved", resp.request_id_);
        sendResponse(*client, 0, out);
        return;
    }
    std::string error;
    UniqueFd fd = openPicked(out.path_, req.save_mode, error);
    if (!fd) {
        LOG_WARN("FileChooserService: request {}: {}", resp.request_id_, error);
        out.count_ = 0;
        std::memset(out.path_, 0, sizeof(out.path_));
        std::strncpy(out.path_, error.c_str(), sizeof(out.path_) - 1);
        sendResponse(*client, req.tid, out);
        return;
    }
    out.count_ = 1;
    if (on_given) on_given(*client, out.path_);
    sendResponse(*client, req.tid, out, fd.get());   // the kernel dups it for the app
    LOG_INFO("FileChooserService: request {} resolved with a descriptor", resp.request_id_);
}

void FileChooserService::handOver(uint32_t id, uint32_t tid, const std::shared_ptr<IpcSocket>& client) noexcept {
    if (!client) return;
    shared::FileChooserResponse out{};
    out.opcode_ = static_cast<uint32_t>(shared::FileChooserOpcode::Response);
    out.request_id_ = id;
    std::string path;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = std::find_if(picked_.begin(), picked_.end(), [&](const Picked& p) { return p.id == id && p.requester.lock() == client; });
        if (it != picked_.end()) {
            out.count_ = static_cast<uint32_t>(it->paths.size());   // (with this one)
            path = std::move(it->paths.front());
            it->paths.erase(it->paths.begin());
            if (it->paths.empty()) picked_.erase(it);
        }
    }
    if (path.empty()) {
        sendResponse(*client, tid, out);
        return;
    }
    // (One that can't be opened says why in path_, with no descriptor; the others still come.)
    std::string error;
    const UniqueFd fd = openPicked(path.c_str(), false, error);
    if (!fd) LOG_WARN("FileChooserService: request {}: {}", id, error);
    if (fd && on_given) on_given(*client, path);
    std::strncpy(out.path_, fd ? path.c_str() : error.c_str(), sizeof(out.path_) - 1);
    sendResponse(*client, tid, out, fd ? fd.get() : -1);
}

} // namespace fbx::xserver
