#pragma once

// A shell in a jail (jail_plan.h), as xsessiond starts it, as root. Not used by anything
// but xsessiond.

#include <sys/types.h>

namespace fbx::xserver::jailshell {

// The account's shell, started on `pty` (the slave end of a pseudo-terminal) in its jail,
// which is made first if it isn't there. 0, or an errno: EPERM for an account that may not
// have one, ENOTTY for a descriptor that isn't such a terminal, EAGAIN for too many at once.
// `pty` stays the caller's to close.
[[nodiscard]] int start(uid_t uid, int pty) noexcept;

// The account's desktop session ended: everything running in its jail ends, and the jail
// is taken apart. Nothing happens if there is none.
void end(uid_t uid) noexcept;

// At xsessiond's start: what a crash or a power cut left of any of them.
void cleanUp() noexcept;

}  // namespace fbx::xserver::jailshell
