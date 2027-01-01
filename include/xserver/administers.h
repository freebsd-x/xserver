#pragma once

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <sys/param.h>
#include <unistd.h>

namespace fbx::xserver {

// Does this desktop's user administer the computer: in the group wheel (group 0), or root?
// Asked of the process itself, so it is as the sign-in made it. What only such a one has:
// all of the computer in Files (to read), a shell of their own in Terminal, and the
// consoles behind Ctrl+Alt+F1…F12.
// (FBX_TEST_ORDINARY=1, for a test: as anybody else. It can only take away.)
[[nodiscard]] inline bool administers() noexcept {
    if (const char* t = std::getenv("FBX_TEST_ORDINARY"); t && *t == '1') return false;
    if (::geteuid() == 0 || ::getegid() == 0) return true;
    gid_t in[NGROUPS_MAX + 1];
    const int n = ::getgroups(static_cast<int>(std::size(in)), in);
    return std::any_of(in, in + std::max(0, n), [](gid_t g) { return g == 0; });
}

}  // namespace fbx::xserver
