#pragma once

#include "shared/protocol.h"
#include <memory>
#include <string>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Sharing: folders of this computer shared with other computers (SMB), for Files'
// "Share this folder" and Settings > Sharing only. The list is xsessiond's (share_listener.h,
// readable by everyone); a change is the whole of the caller's list again, sent as the root
// action sharing.set, which only an administrator may ask for. Off the event loop.
class SharingService {
public:
    static void ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;

    // For the tests: the sharing file elsewhere (as xsessiond's XSESSIOND_SHARING).
    static void useFile(std::string path);
};

}  // namespace fbx::xserver
