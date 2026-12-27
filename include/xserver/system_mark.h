// The file that says what kind of system this is: /etc/freebsdx-live (the live USB stick) or
// /etc/freebsdx-recovery (the recovery partition). An installed system has neither. Either
// lets "live" in without a password, so only a plain file of `owner`'s (root's) that nobody
// else can write counts: never a link, never one somebody else put there.
#pragma once

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace fbx::xserver {

inline constexpr const char* kRecoveryMark = "/etc/freebsdx-recovery";
inline constexpr const char* kLiveMark = "/etc/freebsdx-live";

inline bool systemMarked(const char* mark, uid_t owner = 0) noexcept {
    struct stat st{};
    return ::lstat(mark, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == owner && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

// An installed system whose boot menu can start the recovery partition beside it.
inline bool hasRecovery() noexcept {
    return ::access(kLiveMark, F_OK) != 0 && ::access(kRecoveryMark, F_OK) != 0 &&
           ::access("/dev/gpt/fbx-recovery", F_OK) == 0 && ::access("/boot/lua/local.lua", F_OK) == 0;
}

}  // namespace fbx::xserver
