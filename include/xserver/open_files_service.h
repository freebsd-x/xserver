#pragma once

#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <memory>
#include <string>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.OpenFiles (protocol/open_files.h): what each app has open, kept while "Open the
// apps from last time" is on, and only then.
class OpenFilesService {
public:
    static void init() noexcept;                       // (reads what the last session left)
    static void handleMessage(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept;
    // The person opened `path` in the app `client` is, through the desktop: picked or dropped.
    static void given(const IpcSocket& client, const std::string& path) noexcept;
    static void tick() noexcept;                       // every second
};

}  // namespace fbx::xserver
