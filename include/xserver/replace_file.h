#pragma once
// A small file saved whole: written beside the old one, then put in its place. Written
// straight over it, a power cut left half of one, or none. (What the user makes goes
// through safe_store.h, which also waits for the disk.)

#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>

namespace fbx::xserver {

inline bool replaceFile(const std::string& path, std::string_view content) noexcept {
    const std::string part = path + ".part";
    const int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = true;
    while (ok && !content.empty()) {
        const ssize_t n = ::write(fd, content.data(), content.size());
        if (n > 0) content.remove_prefix(static_cast<size_t>(n));
        else ok = false;
    }
    ok = ::close(fd) == 0 && ok && ::rename(part.c_str(), path.c_str()) == 0;
    if (!ok) (void)::unlink(part.c_str());
    return ok;
}

}  // namespace fbx::xserver
