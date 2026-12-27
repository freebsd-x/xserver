#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <string>

namespace fbx::xserver {

// com.freebsdx.PkgUpdates — the Settings "Software Updates" view of available
// package upgrades (ListUpdates → paged PkgUpdatePage) from `pkg upgrade -n`.
// Looking for and installing a new FreeBSD-X: the root daemon (xsessiond) does it,
// in freebsdx-update; this starts it and reports on it.
class PkgUpdatesService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// The package freebsd-x-shares, with which Files opens shared folders: installs it if it's to,
// or says how that goes, waiting for a change for a second or two (not for the compositor's own
// thread). 0: it's here; EINPROGRESS; ENOENT: it isn't; ECANCELED: it couldn't be, and `why`.
int shareHelper(bool install, std::string& why);

}  // namespace fbx::xserver
