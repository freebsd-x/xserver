#pragma once

#include "shared/protocol.h"
#include <memory>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Sticks (protocol/sticks.h). A thread waits for devd to say that a disk came
// or went; opening and ejecting are the root service's (disk.mount, disk.unmount, usb.eject).
// A headless desktop never looks at the computer's own disks: only at FBX_TEST_STICKS, a
// folder a test writes a made-up list into.
class SticksService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
