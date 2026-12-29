#include "xserver/media_folder_service.h"

#include "shared/logger.h"
#include "xserver/file_chooser_service.h"
#include "xserver/file_ops.h"
#include "xserver/ipc_socket.h"
#include "xserver/path_policy.h"
#include "xserver/peer_identity.h"
#include "xserver/user_files.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/capsicum.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fbx::xserver {

std::map<std::string, std::string>& MediaFolders::load() {
    if (loaded_) return folders_;
    loaded_ = true;
    const std::string text = userfiles::readFile(file_).value_or("");
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t tab = line.find('\t');
        if (tab != std::string::npos && tab > 0 && line.size() > tab + 1 && line[tab + 1] == '/')
            folders_[line.substr(0, tab)] = line.substr(tab + 1);
    }
    return folders_;
}

std::string MediaFolders::get(const std::string& app) {
    const auto& all = load();
    const auto it = all.find(app);
    return it == all.end() ? std::string{} : it->second;
}

std::vector<std::pair<std::string, std::string>> MediaFolders::list() {
    const auto& all = load();
    return {all.begin(), all.end()};
}

bool MediaFolders::set(const std::string& app, const std::string& folder) {
    if (app.empty() || app.find_first_of("\t\n") != std::string::npos || folder.find('\n') != std::string::npos) return false;
    auto& all = load();
    if (folder.empty()) all.erase(app);
    else all[app] = folder;
    std::string text;
    for (const auto& [a, f] : all) text += a + '\t' + f + '\n';
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(file_).parent_path(), ec);
    return userfiles::writeFileAtomic(file_, text, 0600);
}

std::string MediaFolders::allowed(const std::string& path, const std::string& home,
                                  const std::vector<std::string>& drives, std::string& error) {
    const std::string real = pathpolicy::resolveWithin(path, {"/"});
    std::error_code ec;
    if (real.empty() || !std::filesystem::is_directory(real, ec)) { error = "That folder isn't there any more."; return {}; }
    const std::string my_home = pathpolicy::resolveWithin(home, {"/"}), tmp = pathpolicy::resolveWithin("/tmp", {"/"});
    std::string root;
    bool whole = false;   // the area itself may be chosen
    if (!my_home.empty() && pathpolicy::inside(real, my_home)) root = my_home;
    else if (!tmp.empty() && pathpolicy::inside(real, tmp)) root = tmp;
    else
        for (const std::string& d : drives)
            if (const std::string at = pathpolicy::resolveWithin(d, {"/"}); !at.empty() && at != "/" && pathpolicy::inside(real, at)) {
                root = at;
                whole = true;
                break;
            }
    if (root.empty()) { error = "Choose a folder in your home folder or on a drive."; return {}; }
    if (real == root && !whole) { error = "Choose a folder inside it, such as Music or Videos."; return {}; }
    if (real.find("/.", root.size()) != std::string::npos) { error = "Hidden folders can't be chosen."; return {}; }
    return real;
}

UniqueFd MediaFolders::open(const std::string& folder, std::string& error, bool write) noexcept {
    UniqueFd fd(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) { error = std::strerror(errno); return {}; }
    // What's opened through it has no more rights than it has: to be read. (With limited
    // rights, the kernel also follows no ".." and no link out of it.)
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_LOOKUP, CAP_READ, CAP_SEEK, CAP_FSTAT, CAP_FSTATAT, CAP_FSTATFS, CAP_FCNTL);
    if (write)
        cap_rights_set(&rights, CAP_WRITE, CAP_FTRUNCATE, CAP_FSYNC, CAP_CREATE, CAP_FCHMOD, CAP_MKDIRAT, CAP_UNLINKAT,
                       CAP_RENAMEAT_SOURCE, CAP_RENAMEAT_TARGET);
    if (::cap_rights_limit(fd.get(), &rights) != 0) { error = std::strerror(errno); return {}; }
    return fd;
}

MediaFolders& MediaFolderService::store() {
    static MediaFolders s(userfiles::homeDir() + "/.config/freebsd-x/media-folders");
    return s;
}

namespace {
constexpr const char* kApps[] = {"musicplayer", "videoplayer", "imageviewer", "code"};

std::string appOf(int fd) noexcept {
    for (const char* a : kApps)
        if (peer::isOneOf(fd, {a})) return a;
    return {};
}

shared::XBusMessage message(shared::MediaFolderOpcode op, uint32_t tid) noexcept {
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    m.opcode_ = static_cast<uint32_t>(op);
    std::strncpy(m.service_name_, "com.freebsdx.MediaFolder", sizeof(m.service_name_) - 1);
    return m;
}

void answer(IpcSocket& to, shared::MediaFolderOpcode op, uint32_t tid, shared::MediaFolderState state,
            const std::string& words = {}, int fd = -1) noexcept {
    shared::MediaFolderReply r{};
    r.state_ = static_cast<uint32_t>(state);
    std::memcpy(r.folder_, words.data(), std::min(words.size(), sizeof(r.folder_) - 1));
    shared::XBusMessage m = message(op, tid);
    std::memcpy(m.payload_, &r, sizeof(r));
    (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, false, fd);
}

std::string check(const std::string& path, std::string& error) {
    std::vector<std::string> drives;
    for (const auto& d : fileops::drives()) drives.push_back(d.path);
    return MediaFolders::allowed(path, userfiles::homeDir(), drives, error);
}

void give(IpcSocket& to, shared::MediaFolderOpcode op, uint32_t tid, const std::string& app, const std::string& folder) {
    std::string error;
    const std::string real = check(folder, error);
    UniqueFd fd = real.empty() ? UniqueFd{} : MediaFolders::open(real, error, app == "code");
    if (!fd) return answer(to, op, tid, shared::MediaFolderState::Failed, error);
    answer(to, op, tid, shared::MediaFolderState::Given, real, fd.get());
}

// The apps connected, to tell one its folder was taken back.
std::vector<std::pair<std::string, std::weak_ptr<IpcSocket>>> g_holders;
}  // namespace

std::string MediaFolderService::codeFolder() {
    const std::string folder = store().get("code");
    std::string error;
    return folder.empty() ? folder : check(folder, error);
}

void MediaFolderService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::MediaFolderOpcode;
    using S = shared::MediaFolderState;
    if (!client) return;
    const auto op = static_cast<O>(msg.opcode_);
    const uint32_t tid = msg.transaction_id_;
    try {
        if (op == O::List || op == O::Revoke) {
            if (!peer::isOneOf(client->fd(), {"settings"}) && !client->isTrusted())
                return answer(*client, op, tid, S::Failed, "Only Settings may do that.");
            if (op == O::List) {
                uint32_t which = 0;
                std::memcpy(&which, msg.payload_, sizeof(which));
                const auto all = store().list();
                shared::MediaFolderEntry e{};
                e.index_ = which;
                e.count_ = static_cast<uint32_t>(all.size());
                if (which < all.size()) {
                    std::strncpy(e.app_, all[which].first.c_str(), sizeof(e.app_) - 1);
                    std::strncpy(e.folder_, all[which].second.c_str(), sizeof(e.folder_) - 1);
                }
                shared::XBusMessage m = message(op, tid);
                std::memcpy(m.payload_, &e, sizeof(e));
                (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
                return;
            }
            shared::MediaFolderEntry e{};
            std::memcpy(&e, msg.payload_, sizeof(e));
            e.app_[sizeof(e.app_) - 1] = '\0';
            if (!store().set(e.app_, "")) return answer(*client, op, tid, S::Failed, "That couldn't be saved.");
            LOG_INFO("MediaFolder: {} has no folder any more", e.app_);
            if (std::strcmp(e.app_, "code") == 0 && on_code_folder_gone) on_code_folder_gone();       // (what it runs there ends too)
            for (const auto& [app, held] : g_holders)
                if (app == e.app_)
                    if (auto c = held.lock()) answer(*c, O::Revoked, 0, S::None);
            std::erase_if(g_holders, [&](const auto& h) { return h.first == e.app_ || h.second.expired(); });
            return answer(*client, op, tid, S::None);
        }

        const std::string app = appOf(client->fd());
        if (app.empty()) return answer(*client, op, tid, S::Failed, "This app can't have a folder.");
        const auto held = [app, client] {
            std::erase_if(g_holders, [&](const auto& h) { return h.second.expired() || h.second.lock() == client; });
            g_holders.emplace_back(app, client);
        };
        if (op == O::Open) {
            const std::string folder = store().get(app);
            if (folder.empty()) return answer(*client, op, tid, S::None);
            held();
            return give(*client, op, tid, app, folder);
        }
        if (op == O::Forget) {
            const bool ok = store().set(app, "");
            return answer(*client, op, tid, ok ? S::None : S::Failed, ok ? "" : "That couldn't be saved.");
        }
        if (op != O::Choose) return answer(*client, op, tid, S::Failed, "Unknown request.");
        const std::string title = app == "code" ? "Choose the folder to work in" : app == "musicplayer" ? "Choose the folder your music is in" : app == "imageviewer" ? "Choose the folder your pictures are in" : "Choose the folder your videos are in";
        FileChooserService::askForFolder(title, store().get(app), client,
            [app, op, tid, held, weak = std::weak_ptr<IpcSocket>(client)](bool chosen, const std::string& path) {
                const auto to = weak.lock();
                if (!to) return;
                if (!chosen) return answer(*to, op, tid, path.empty() ? S::Cancelled : S::Failed, path);
                std::string error;
                const std::string real = check(path, error);
                if (real.empty()) return answer(*to, op, tid, S::Failed, error);
                if (real.size() >= sizeof(shared::MediaFolderEntry::folder_)) return answer(*to, op, tid, S::Failed, "That folder's path is too long.");
                if (!store().set(app, real)) return answer(*to, op, tid, S::Failed, "That couldn't be saved.");
                LOG_INFO("MediaFolder: {} may {} a folder the user chose", app, app == "code" ? "work in" : "read");
                if (app == "code" && on_code_folder_gone) on_code_folder_gone();       // (they ran in the folder before)
                held();
                give(*to, op, tid, app, real);
            });
    } catch (...) { answer(*client, op, tid, S::Failed, "Something went wrong."); }
}

}  // namespace fbx::xserver
