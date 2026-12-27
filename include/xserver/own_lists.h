#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>

namespace fbx::xserver {

// Short lists of the person's own, each in a file of theirs that other programs read too.
// Handled by the data helper (xdata). Every request gets a reply echoing transaction_id_
// (an empty one to a change); what changed something is told to everyone.

// com.freebsdx.SshKeys — ~/.ssh/authorized_keys (+ known_hosts count).
// RemoveKey rewrites the file atomically, mode 0600.
class SshKeysService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.EnvVars — the compositor's inherited environment (read-only)
// plus the user's overrides in ~/.config/freebsdx/environment (editable),
// which xshell applies to every app it launches.
class EnvVarsService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

// com.freebsdx.TextReplacement — ~/.config/freebsdx/text-replacements
// (shared/text_replace.h), which xkit text fields expand as you type.
class TextReplacementService {
public:
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
