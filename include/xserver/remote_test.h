#pragma once

// --remote-test=<file>: a live desktop that a test runner drives (scripts/remote-test).
// What com.freebsdx.Headless refuses on a live seat (input, the screen's pixels) is then
// open to connections that show the file's secret, and to no other: an app's are refused
// as ever. The file is the runner's, made for the one run, and gone once it's read.

#include <cstdint>
#include <span>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fbx::xserver::remote_test {

inline constexpr size_t kTokenSize = 64;

// The secret in `path`, or "" if it isn't one only we could have been given: a plain
// file of ours that nobody else may read, holding exactly kTokenSize characters.
inline std::string takeToken(const std::string& path) noexcept {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st{};
    std::string token(kTokenSize, '\0');
    const bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid() &&
                    (st.st_mode & 077) == 0 && st.st_size == static_cast<off_t>(kTokenSize) &&
                    ::read(fd, token.data(), kTokenSize) == static_cast<ssize_t>(kTokenSize) &&
                    token.find('\0') == std::string::npos;
    ::close(fd);
    if (!ok) return {};
    (void)::unlink(path.c_str());
    return token;
}

// Compared in full whatever differs, so the time taken tells nothing.
inline bool matches(const std::string& token, std::span<const uint8_t> shown) noexcept {
    if (token.size() != kTokenSize || shown.size() < kTokenSize) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < kTokenSize; ++i) diff |= static_cast<uint8_t>(token[i]) ^ shown[i];
    return diff == 0;
}

}  // namespace fbx::xserver::remote_test
