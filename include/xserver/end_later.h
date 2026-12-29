#pragma once

#include "shared/aside.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <sys/wait.h>
#include <thread>

namespace fbx::xserver::spawn {

// Ends a program this one started, without waiting for it here: asked to (SIGTERM), made to
// when it hasn't within `patience`, and seen off either way. (Asked and looked at once, it hadn't
// ended yet: every unlock left a finished lock screen among the processes, every recording its
// recorder, for as long as the session went on.)
inline void endLater(pid_t pid, std::chrono::milliseconds patience = std::chrono::seconds(5)) noexcept {
    if (pid <= 0) return;
    (void)::kill(pid, SIGTERM);
    fbx::aside([pid, patience] {
        const auto end = std::chrono::steady_clock::now() + patience;
        while (true) {
            const pid_t r = ::waitpid(pid, nullptr, WNOHANG);
            if (r > 0 || (r < 0 && errno != EINTR)) return;      // (or seen off by somebody else)
            if (std::chrono::steady_clock::now() >= end) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        (void)::kill(pid, SIGKILL);                              // (still ours: its number is no one else's)
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    });
}

}  // namespace fbx::xserver::spawn
