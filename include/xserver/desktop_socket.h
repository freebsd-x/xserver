#pragma once

// Where your own desktop listens, for commands run from outside it (a console,
// ssh): with each person's own desktop (xsessiond-design §17) that is
// $XDG_RUNTIME_DIR/freebsdx.sock, not the one /tmp/freebsdx.sock a desktop
// started by fbx-startx has. In order: $XBUS_SOCKET (inside a desktop, its
// own); $XDG_RUNTIME_DIR's, or /var/run/xdg/<you>'s, if a socket is there;
// else the usual one.

#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

namespace fbx::xserver {

inline std::string desktopSocket() {
    if (const char* s = std::getenv("XBUS_SOCKET"); s && *s) return s;
    const auto there = [](const std::string& p) {
        struct stat st{};
        return ::stat(p.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
    };
    if (const char* d = std::getenv("XDG_RUNTIME_DIR"); d && *d)
        if (std::string p = std::string(d) + "/freebsdx.sock"; there(p)) return p;
    if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_name)
        if (std::string p = std::string("/var/run/xdg/") + pw->pw_name + "/freebsdx.sock"; there(p)) return p;
    return "/tmp/freebsdx.sock";
}

}  // namespace fbx::xserver
