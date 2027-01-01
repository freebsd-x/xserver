#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.FileChooser
// Queues open/save requests from apps, asks the shell (and only the shell) to
// present the picker, and routes its Respond to the requester alone: which file
// someone chose is nobody else's business. OpenFd/SaveFd are the powerbox — the
// compositor opens the file and the reply carries the descriptor.
class FileChooserService {
public:
    // `path` opened for an app, with only the rights reading and saving it need. Regular
    // files only; otherwise `error` says why not. For a choice of the user's, nothing else.
    static UniqueFd openPicked(const char* path, bool save, std::string& error) noexcept;

    static void init() noexcept;
    // Called for each file handed to an app (OpenFilesService's; tests go without).
    static inline std::function<void(const IpcSocket& app, const std::string& path)> on_given;

    // Called by dispatcher for OpenFile/OpenFiles/SaveFile/OpenFd/SaveFd — assigns
    // request_id and asks the shell to show the picker. The path requests get an
    // immediate ack (with request_id); the fd requests get their one reply when
    // the user has answered.
    static void requestOpen(uint32_t opcode, uint32_t tid,
                            const shared::FileChooserRequest& req,
                            std::shared_ptr<IpcSocket> client) noexcept;

    // For the compositor's own use: the user picks a folder. `done`: chosen and its path,
    // or not, and why if it couldn't be asked ("" when they cancelled). Dropped if
    // `client`, who it's for, is gone by then.
    static void askForFolder(const std::string& title, const std::string& start, std::shared_ptr<IpcSocket> client,
                             std::function<void(bool chosen, const std::string& path)> done) noexcept;
    // The same, for a file to save, `start` as SaveFd's initialDir. Asked (`done` comes
    // later, once the user has answered) or false: nobody to ask (`done` not called).
    static bool askToSave(const std::string& title, const std::string& start, std::shared_ptr<IpcSocket> client,
                          std::function<void(bool chosen, const std::string& path)> done) noexcept;

    // The shell started again, and its picker went with the one before: shown once more.
    static void askAgain() noexcept;

    // The windows as they are now: `top` is the one in front and `owner` whose it is (0 and
    // none: no window shows), `has_window` whether a client has any. The picker goes with the
    // one that asked; asked for from behind, it shows until another window comes to the front.
    static void windowsNow(uint32_t top, const std::shared_ptr<IpcSocket>& owner,
                           const std::function<bool(const std::shared_ptr<IpcSocket>&)>& has_window) noexcept;

    // Called by dispatcher for Respond (the shell sends the user's selection;
    // apps are refused before this) — answers the requester.
    static void handleRespond(const shared::FileChooserResponse& resp) noexcept;

    // NextFd: the next of the files picked for `client`'s OpenFds. Anyone else's ask, or
    // one too many, is answered with count_ 0.
    static void handOver(uint32_t id, uint32_t tid, const std::shared_ptr<IpcSocket>& client) noexcept;

private:
    // The shell asked for the compositor's own sake; `done` once answered. False: no shell.
    static bool askShell(const std::string& title, const std::string& start, bool folder, std::shared_ptr<IpcSocket> client,
                         std::function<void(bool, const std::string&)> done) noexcept;
    struct PendingRequest {
        uint32_t                 id;
        std::weak_ptr<IpcSocket> requester;
        bool                     multi_select;
        bool                     save_mode;
        bool                     wants_fd;   // OpenFd / SaveFd: reply with a descriptor
        uint32_t                 tid;        // ...to this Call
        std::function<void(bool, const std::string&)> done{};   // askForFolder's
        shared::FileChooserRequest shown{};                     // what the shell was told
        std::vector<std::string> several{};                     // OpenFds: picked so far
        bool     away = false;                                  // the shell was told to put it away
        std::optional<uint32_t> asked_over{};                   // the window in front when it was asked for, until that changes
    };
    // Picked, and not all handed over yet.
    struct Picked {
        uint32_t                 id;
        std::weak_ptr<IpcSocket> requester;
        std::vector<std::string> paths;   // (the next first)
    };
    static std::vector<Picked> picked_;
    static void keep(uint32_t id, const shared::FileChooserRequest& req) noexcept;

    static std::mutex                    mutex_;
    static std::vector<PendingRequest>   pending_;
    static uint32_t                      next_id_;
};

} // namespace fbx::xserver
