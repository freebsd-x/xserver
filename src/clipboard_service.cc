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

// To the Wayland bridge, unless it's who changed it (xbus_dispatcher.cc).
void tellClipboardChanged(const IpcSocket* by, bool picture);

std::mutex  ClipboardService::mutex_;
std::string ClipboardService::clipboard_data_, ClipboardService::picture_;
std::atomic<uint64_t> ClipboardService::changes_{0};

namespace {

// Text past what a message holds travels in an anonymous shared-memory file, both
// ways: with a SetClipboard, and with a GetClipboard's reply (whose payload still
// has the first 255 bytes, for clients that don't look for the file).
constexpr size_t kMaxClipboard = 8u << 20;   // 8 MiB: a log, not a disk image

constexpr size_t kMaxPicture   = 64u << 20;

std::string readAll(int fd, size_t most) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return {};
    const size_t size = std::min(static_cast<size_t>(st.st_size), most);
    std::string text(size, '\0');
    size_t got = 0;
    while (got < size) {
        const ssize_t n = ::pread(fd, text.data() + got, size - got, static_cast<off_t>(got));
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    text.resize(got);
    return text;
}

std::string readText(int fd) {
    std::string text = readAll(fd, kMaxClipboard);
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

std::string ClipboardService::text() noexcept {
    try {
        std::lock_guard lock(mutex_);
        return clipboard_data_;
    } catch (...) {
        return {};
    }
}

void ClipboardService::set(std::string text) noexcept {
    {
        std::lock_guard lock(mutex_);
        clipboard_data_ = std::move(text);
        picture_.clear();
        ++changes_;
    }
    tellClipboardChanged(nullptr, false);
}

void ClipboardService::setPicture(std::string png) noexcept {
    {
        std::lock_guard lock(mutex_);
        picture_ = std::move(png);
        clipboard_data_.clear();
        ++changes_;
    }
    tellClipboardChanged(nullptr, true);
}

void ClipboardService::greetBridge() noexcept {
    bool any = false, picture = false;
    {
        std::lock_guard lock(mutex_);
        picture = !picture_.empty();
        any = picture || !clipboard_data_.empty();
    }
    if (any) tellClipboardChanged(nullptr, picture);
}

bool ClipboardService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, bool has_focus,
                                      UniqueFd* fd) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Clipboard") != 0) return false;

    if (!has_focus) {
        std::cerr << "[ClipboardService] Security Alert: Denied clipboard access to background app.\n";
        return false;
    }

    shared::XBusMessage response = msg;
    UniqueFd reply_fd;
    using Op = shared::ClipboardOpcode;

    switch (static_cast<Op>(msg.opcode_)) {
        case Op::SetText: {
            std::string text;
            if (fd && *fd) text = readText(fd->get());
            else {
                const char* p = reinterpret_cast<const char*>(msg.payload_);
                text.assign(p, ::strnlen(p, sizeof(msg.payload_)));
            }
            std::cout << "[ClipboardService] Set " << text.size() << " bytes" << std::endl;
            ClipboardHistoryService::record(text);
            {
                std::lock_guard lock(mutex_);
                clipboard_data_ = std::move(text);
                picture_.clear();
                ++changes_;
            }
            tellClipboardChanged(client.get(), false);
            break;
        }
        case Op::GetText: {
            std::lock_guard lock(mutex_);
            std::memset(response.payload_, 0, sizeof(response.payload_));
            std::memcpy(response.payload_, clipboard_data_.data(), std::min(clipboard_data_.size(), sizeof(response.payload_) - 1));
            if (clipboard_data_.size() >= sizeof(response.payload_)) reply_fd = textFd(clipboard_data_);
            break;
        }
        case Op::SetPicture: {
            std::string png = fd && *fd ? readAll(fd->get(), kMaxPicture) : std::string{};
            if (!png.starts_with("\x89PNG\r\n\x1a\n")) return false;
            std::cout << "[ClipboardService] Set a picture, " << png.size() << " bytes" << std::endl;
            {
                std::lock_guard lock(mutex_);
                picture_ = std::move(png);
                clipboard_data_.clear();
                ++changes_;
            }
            tellClipboardChanged(client.get(), true);
            break;
        }
        case Op::GetPicture: {
            std::lock_guard lock(mutex_);
            std::memset(response.payload_, 0, sizeof(response.payload_));
            const uint32_t size = static_cast<uint32_t>(picture_.size());
            std::memcpy(response.payload_, &size, sizeof(size));
            if (size) reply_fd = textFd(picture_);
            break;
        }
        default: return false;
    }

    std::span<const uint8_t> resp_span(reinterpret_cast<const uint8_t*>(&response), sizeof(response));
    (void)client->sendSurely(resp_span, false, reply_fd ? reply_fd.get() : -1);
    return true;
}

} // namespace fbx::xserver
