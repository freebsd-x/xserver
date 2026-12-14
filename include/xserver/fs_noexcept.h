#pragma once

// std::filesystem calls that report failure instead of throwing. The
// compositor handles messages in noexcept code: a throwing call there (a
// permission error, a full disk, an NFS home, ~/.config/freebsd-x being a
// file) terminated the whole desktop. Found by the XBus fuzzer (review #6).

#include <filesystem>
#include <system_error>

namespace fbx::xserver::fsn {

inline bool exists(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

inline bool isDirectory(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    return std::filesystem::is_directory(p, ec);
}

inline void removeAll(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
}

}  // namespace fbx::xserver::fsn
