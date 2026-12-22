#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/web_data.h"
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.WebData — the Browser's bookmarks and history (web_data.h), for the
// browser and xwebview only. On disk: the Browser's data folder, browser/bookmarks and history, each
// written whole beside the old one (safe_store.h).
class WebDataService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd = -1) noexcept;

private:
    static void saveBookmarks();
    static void saveHistory();
    static void changed() noexcept;

    static std::mutex                  mutex_;
    static std::vector<webdata::Entry> bookmarks_, history_;
    static std::string                 dir_;   // "" if it can't be read: nothing is saved then
};

}  // namespace fbx::xserver
