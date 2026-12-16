#pragma once

#include "shared/protocol.h"
#include <string>
#include <memory>
#include <mutex>
#include <span>

namespace fbx::xserver {

class IpcSocket;
class UniqueFd;

class ClipboardService {
public:
    // fd: what came with the message; a SetClipboard's text when it's longer than a
    // message holds (a shared-memory file).
    static bool ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, bool has_focus,
                               UniqueFd* fd = nullptr) noexcept;

    // Puts `text` on the clipboard (an entry picked from the history).
    static void set(std::string text) noexcept;
    // Or a picture, a PNG, in the place of any text. (From any thread.)
    static void setPicture(std::string png) noexcept;
    // The Wayland bridge has come: it's told what there is.
    static void greetBridge() noexcept;

private:
    static std::mutex mutex_;
    static std::string clipboard_data_, picture_;
};

} // namespace fbx::xserver
