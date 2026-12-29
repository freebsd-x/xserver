#pragma once
#include <atomic>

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
    // The text there is now (empty: none, or a picture), and a count that's another each
    // time the clipboard changes. (From any thread: Remote Desktop's visitors.)
    static std::string text() noexcept;
    static uint64_t changes() noexcept { return changes_.load(); }
    // The Wayland bridge has come: it's told what there is.
    static void greetBridge() noexcept;

private:
    static std::mutex mutex_;
    static std::atomic<uint64_t> changes_;
    static std::string clipboard_data_, picture_;
};

} // namespace fbx::xserver
