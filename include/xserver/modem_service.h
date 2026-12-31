// SPDX-License-Identifier: MIT
#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"

#include <memory>

namespace fbx::xserver {

// com.freebsdx.Modem — mobile internet from a modem (ROADMAP "Mobile internet"; the wire in
// shared/protocol/network.h, what modems say in xserver/modem_info.h).
//
// Looks every few seconds, on a thread of its own, for a modem of the three kinds: an MBIM one
// (umbN, the driver's status), a dongle or phone that is a network card (ueN from a modem
// maker's or a phone's driver), or one speaking AT on a serial port (u3g: shown, not used to go
// online, as FreeBSD 15 has no PPP). What changes is broadcast (ModemChanged).
// The SIM's PIN, going online and offline are xsessiond's (modem.pin, modem.connect,
// modem.disconnect), asked on a worker: a connection can take half a minute.
//
// A test gives a made-up modem: FBX_TEST_MODEM names a file of "key=value" lines (kind, iface,
// sim, reg, tech, dbm, provider, model, connected, address, pin_tries, roaming), read each look.
class ModemService {
public:
    static void init() noexcept;
    static void ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;
    [[nodiscard]] static shared::ModemStatus status() noexcept;
    static void lookNow() noexcept;          // (as a request is answered, or a USB device comes)
};

}  // namespace fbx::xserver
