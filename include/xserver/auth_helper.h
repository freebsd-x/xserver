#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fbx::xserver {

// Try the xsessiond daemon (phase 1 of the unified seat/session daemon — see
// docs/xsessiond-design.md): 1 success, 0 reject, -1 if the daemon isn't
// reachable (caller falls back to in-process PAM). Definition in
// xsessiond_client.cc.
int authViaXsessiond(const char* user, const char* password) noexcept;
// A PIN in place of the password (pin.h), or none to ask whether one may be tried: xsessiond's
// answer (pin::kRight, kWrong, kMayTry, or pin::answer() of why not). xsessiond not reachable:
// as for no PIN, so the password's asked. Takes about 0.14 s (the hash): not on the loop.
int32_t pinViaXsessiond(const char* user, const char* pin) noexcept;

// The sign-in screen xsessiond started (--sign-in-only, design §17): check the
// password and, if it's right, ask xsessiond to start that person's desktop as
// them (LaunchSession) once this compositor has ended. 1 handed over, 0 the
// password is wrong or xsessiond refused, -1 xsessiond isn't reachable.
int launchViaXsessiond(const char* user, const char* password) noexcept;
// The same with a PIN in place of the password (pin.h): `answer` gets xsessiond's answer to it
// (pin::kRight, or why not). 1, 0, -1 and kTooManySignedIn as above.
int launchViaXsessiondPin(const char* user, const char* pin, int32_t& answer) noexcept;
// launchViaXsessiond's answer when the password was right but as many people
// are signed in as may be (xsessiond_desktops): nobody's desktop started.
inline constexpr int kTooManySignedIn = 2;
// Who has a desktop open (switching user), for the sign-in screen only; empty
// if xsessiond won't say.
std::vector<std::string> signedInViaXsessiond() noexcept;
// How many other people have a desktop open (to warn before shutting down), or a negative
// errno (-ENOSYS: one desktop at a time here). On a connection of its own: any thread may.
int32_t othersSignedInViaXsessiond() noexcept;

// Full password check for `service`: tries xsessiond (root daemon), then
// in-process PAM (only works if the compositor runs as root, i.e. dev). The old
// setuid xauthcheck helper is gone: xsessiond superseded it, and an installed
// setuid helper was an unthrottled password oracle for any local user. The
// in-process path runs pam_acct_mgmt after pam_authenticate, so disabled/
// expired/locked accounts are rejected even with a correct password. Shared by
// the login greeter and the screen locker so both enforce the same policy.
// Definition in login_service.cc. Does NOT throttle — callers gate via
// AuthThrottle first.
bool pamAuthenticateFull(const char* service, const char* user,
                         const char* password) noexcept;

} // namespace fbx::xserver
