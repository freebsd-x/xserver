#pragma once

#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace fbx::xserver {

class IpcSocket;

// The folders the user let a player read (and Code work in), by the app's executable, in one small file.
class MediaFolders {
public:
    explicit MediaFolders(std::string file) : file_(std::move(file)) {}

    [[nodiscard]] std::string get(const std::string& app);
    bool set(const std::string& app, const std::string& folder);   // "" takes it back
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> list();

    // `path` with its links resolved if a player may be given it, else "" and `error` says
    // why: a folder inside the home folder, inside /tmp, or a drive; never the whole home
    // folder, and nothing hidden (keys, passwords and settings are kept in those).
    [[nodiscard]] static std::string allowed(const std::string& path, const std::string& home,
                                             const std::vector<std::string>& drives, std::string& error);
    // Open for reading only, and only what's in it: the kernel holds the app to both.
    // `write`: what's in it may also be written, made, renamed and removed (Code).
    [[nodiscard]] static UniqueFd open(const std::string& folder, std::string& error, bool write = false) noexcept;

private:
    std::map<std::string, std::string>& load();
    std::string file_;
    bool loaded_ = false;
    std::map<std::string, std::string> folders_;
};

// com.freebsdx.MediaFolder (protocol/media_folder.h). Only for the apps in kApps.
class MediaFolderService {
public:
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
    static MediaFolders& store();   // ~/.config/freebsd-x/media-folders
    // The folder Code works in, if it has one and may still have it: where what it runs starts.
    [[nodiscard]] static std::string codeFolder();
    // Called when Code's folder is taken back or changed (the Terminal's service ends what runs there).
    static inline std::function<void()> on_code_folder_gone;
};

}  // namespace fbx::xserver
