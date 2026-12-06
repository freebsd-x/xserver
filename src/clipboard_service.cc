#include "xserver/clipboard_service.h"
#include "xserver/clipboard_history_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <iostream>

namespace fbx::xserver {

std::string ClipboardService::clipboard_data_ = "";

namespace {

// Text past what a message holds travels in an anonymous shared-memory file, both
// ways: with a SetClipboard, and with a GetClipboard's reply (whose payload still
// has the first 255 bytes, for clients that don't look for the file).
constexpr size_t kMaxClipboard = 8u << 20;   // 8 MiB: a log, not a disk image

std::string readText(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return {};
    const size_t size = std::min(static_cast<size_t>(st.st_size), kMaxClipboard);
    std::string text(size, '\0');
    size_t got = 0;
    while (got < size) {
        const ssize_t n = ::pread(fd, text.data() + got, size - got, static_cast<off_t>(got));
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    text.resize(got);
    if (const size_t nul = text.find('\0'); nul != std::string::npos) text.resize(nul);
    return text;
}

UniqueFd textFd(const std::string& text) {
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd || ::ftruncate(fd.get(), static_cast<off_t>(text.size())) != 0) return {};
    size_t put = 0;
    while (put < text.size()) {
        const ssize_t n = ::pwrite(fd.get(), text.data() + put, text.size() - put, static_cast<off_t>(put));
        if (n <= 0) return {};
        put += static_cast<size_t>(n);
    }
    return fd;
}

}  // namespace

bool ClipboardService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, bool has_focus,
                                      UniqueFd* fd) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Clipboard") != 0) return false;

    if (!has_focus) {
        std::cerr << "[ClipboardService] Security Alert: Denied clipboard access to background app.\n";
        return false;
    }

    shared::XBusMessage response = msg;
    UniqueFd reply_fd;

    if (msg.opcode_ == 0x01) { // SetClipboard
        if (fd && *fd) {
            clipboard_data_ = readText(fd->get());
        } else {
            const char* p = reinterpret_cast<const char*>(msg.payload_);
            clipboard_data_.assign(p, ::strnlen(p, sizeof(msg.payload_)));
        }
        std::cout << "[ClipboardService] Set " << clipboard_data_.size() << " bytes" << std::endl;
        ClipboardHistoryService::record(clipboard_data_);
    }
    else if (msg.opcode_ == 0x02) { // GetClipboard
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, clipboard_data_.data(), std::min(clipboard_data_.size(), sizeof(response.payload_) - 1));
        if (clipboard_data_.size() >= sizeof(response.payload_)) reply_fd = textFd(clipboard_data_);
    }
    else {
        return false;
    }

    std::span<const uint8_t> resp_span(reinterpret_cast<const uint8_t*>(&response), sizeof(response));
    (void)client->sendMessage(resp_span, reply_fd ? reply_fd.get() : -1);
    return true;
}

} // namespace fbx::xserver
