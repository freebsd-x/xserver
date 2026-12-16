#pragma once
// Text too long for a message, as the shared memory that comes with one.

#include "xserver/unique_fd.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <optional>
#include <string>

namespace fbx::xserver {

// Invalid if there's no memory for it.
inline UniqueFd toShared(const std::string& text) {
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd.isValid() || ::ftruncate(fd.get(), static_cast<off_t>(text.size())) != 0) return {};
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = ::pwrite(fd.get(), text.data() + at, text.size() - at, static_cast<off_t>(at));
        if (n <= 0) return {};
        at += static_cast<size_t>(n);
    }
    return fd;
}

// All of what came: shared memory, or a file that was picked. Nothing if it's longer
// than `most`, or no plain file: reading a pipe or a device could wait for ever.
inline std::optional<std::string> fromShared(int fd, size_t most) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<size_t>(st.st_size) > most) return std::nullopt;
    std::string text(static_cast<size_t>(st.st_size), '\0');
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = ::pread(fd, text.data() + at, text.size() - at, static_cast<off_t>(at));
        if (n < 0) return std::nullopt;
        if (n == 0) { text.resize(at); break; }
        at += static_cast<size_t>(n);
    }
    return text;
}

}  // namespace fbx::xserver
