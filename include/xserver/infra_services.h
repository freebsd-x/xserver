#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// com.freebsdx.NetworkShare — the network shares (infra_parse.h): mounted nfs/smbfs and
// the /etc/fstab entries that aren't mounted, one per page, plus Mount/Unmount as
// the session user. That needs vfs.usermount=1 and a mount point the user
// owns; SMB passwords aren't passed on the command line (mount_smbfs -N reads
// ~/.nsmbrc). Mount/Unmount acks carry a uint32 status: 0 = started,
// otherwise an errno (EPERM: usermount off, ENOTDIR: bad mount point,
// EINVAL: bad host/share/user, ENOTSUP: password given, ENOENT: no such share).
class NetworkShareService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
