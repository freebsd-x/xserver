#pragma once

// Whether the XBus socket at a path may be taken: a desktop that's running is never
// pushed off it. A second compositor that finds one listening stops before it touches
// the seat, the screen or the socket (roadmap 3: a test run can't hurt the live desktop).

#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace fbx::xserver::socketclaim {

enum class State {
    Absent,       // nothing there: it may be made
    Stale,        // a socket nobody listens on (one that ended without tidying): it may go
    Live,         // something answers on it, or can't be told not to: leave it alone
    NotASocket,   // a file, a folder, a link: never removed
};

inline State stateOf(const char* path) {
    struct stat st{};
    if (::lstat(path, &st) != 0) return errno == ENOENT ? State::Absent : State::Live;
    if (!S_ISSOCK(st.st_mode)) return State::NotASocket;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof(a.sun_path)) return State::Live;
    std::strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) return State::Live;
    const int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
    const int e = errno;
    ::close(s);
    if (rc == 0) return State::Live;
    // Refused: nobody's there. Anything else (not ours to open, the wrong kind of socket
    // that something listens on): it may well be in use.
    return e == ECONNREFUSED ? State::Stale : State::Live;
}

// The socket's identity, to remove it at the end only if it's still the one made. Its
// number alone isn't it: once ours is gone, the next file made there may be given the same
// one (it was, on CI's /tmp), so when it was made counts too.
struct Mine { dev_t dev = 0; ino_t ino = 0; time_t born = 0; long born_ns = 0; };
inline Mine identify(const char* path) {
    struct stat st{};
    if (::lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) return {};
#if defined(__FreeBSD__) || defined(__APPLE__)
    return {st.st_dev, st.st_ino, st.st_birthtim.tv_sec, st.st_birthtim.tv_nsec};
#else
    return {st.st_dev, st.st_ino, st.st_ctim.tv_sec, st.st_ctim.tv_nsec};
#endif
}
inline bool stillMine(const char* path, const Mine& m) {
    if (m.ino == 0) return false;
    const Mine now = identify(path);
    return now.dev == m.dev && now.ino == m.ino && now.born == m.born && now.born_ns == m.born_ns;
}

}  // namespace fbx::xserver::socketclaim
