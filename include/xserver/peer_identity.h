#pragma once

#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <sys/user.h>
#include <vector>

// Who is on the other end of a client socket — by the executable it runs, not
// by anything the client says about itself (XAPP_ID is just an environment
// variable). The peer's pid comes from LOCAL_PEERCRED, its binary from
// kern.proc.pathname. A Capsicum-sandboxed app can't exec another binary, so
// it can't pass as a different one; a same-user unsandboxed process could
// already ptrace any of them, so this is the boundary that matters.
namespace fbx::xserver::peer {

// The peer's process id, or 0 if unknown.
inline pid_t pid(int fd) {
    struct xucred xu{};
    socklen_t len = sizeof(xu);
    if (::getsockopt(fd, 0 /* SOL_LOCAL */, LOCAL_PEERCRED, &xu, &len) != 0 || xu.cr_version != XUCRED_VERSION || xu.cr_pid <= 0)
        return 0;
    return xu.cr_pid;
}

// Whose desktop it is may use it: the user the compositor runs as, and root (xsessiond). Where the
// socket lies in a folder of the user's own nobody else gets as far as asking; started by hand
// (startx) it lies in /tmp, and another user of the computer could have passed as Settings.
inline bool mayUseTheDesktop(uid_t peer, uid_t ours) { return peer == ours || peer == 0; }
inline bool isOurUserOrRoot(int fd) {
    struct xucred xu{};
    socklen_t len = sizeof(xu);
    if (::getsockopt(fd, 0 /* SOL_LOCAL */, LOCAL_PEERCRED, &xu, &len) != 0 || xu.cr_version != XUCRED_VERSION) return false;
    return mayUseTheDesktop(xu.cr_uid, ::geteuid());
}

// Whether one of the peer's arguments (past its program's name) starts with `prefix`.
inline bool startedWith(int fd, std::string_view prefix) {
    const pid_t p = pid(fd);
    if (p <= 0) return false;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ARGS, static_cast<int>(p)};
    char args[4096];
    size_t len = sizeof(args);
    if (::sysctl(mib, 4, args, &len, nullptr, 0) != 0 || len == 0) return false;
    const std::string_view all(args, len);
    size_t at = all.find('\0');                  // (its program's name)
    while (at != std::string_view::npos && at + 1 < all.size()) {
        const size_t end = all.find('\0', at + 1);
        if (all.substr(at + 1, (end == std::string_view::npos ? all.size() : end) - at - 1).starts_with(prefix)) return true;
        at = end;
    }
    return false;
}

// The executables of the processes asked about, by pid and start time. The kernel only
// knows a program's path while its file is there: an update replaces the files of a
// running desktop, and without this nobody in it was recognised any more (the seat
// daemon refused the compositor, so the lock screen took no password).
class Seen {
public:
    // `path`: what the kernel says now, "" if it can't. The path to go by.
    std::string remember(pid_t pid, const timeval& started, const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = known_.find(pid);
        const bool same = it != known_.end() && it->second.started.tv_sec == started.tv_sec &&
                          it->second.started.tv_usec == started.tv_usec;
        if (path.empty()) return same ? it->second.path : std::string();
        if (same) it->second.path = path;   // (it may have become another program)
        else {
            if (known_.size() >= 1024) known_.clear();
            known_[pid] = {started, path};
        }
        return path;
    }
private:
    struct Known { timeval started; std::string path; };
    std::mutex mutex_;
    std::map<pid_t, Known> known_;
};

// The real path of the peer's executable, or "" if unknown.
inline std::string executable(int fd) {
    struct xucred xu{};
    socklen_t len = sizeof(xu);
    if (::getsockopt(fd, 0 /* SOL_LOCAL */, LOCAL_PEERCRED, &xu, &len) != 0 ||
        xu.cr_version != XUCRED_VERSION || xu.cr_pid <= 0)
        return {};
    char path[PATH_MAX] = {};
    size_t plen = sizeof(path) - 1;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, xu.cr_pid};
    if (::sysctl(mib, 4, path, &plen, nullptr, 0) != 0) path[0] = '\0';
    char real[PATH_MAX];   // e.g. /home → /usr/home on FreeBSD
    const std::string found = path[0] && ::realpath(path, real) ? std::string(real) : std::string(path);
    struct kinfo_proc kp{};
    size_t len2 = sizeof(kp);
    int who[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, xu.cr_pid};
    if (::sysctl(who, 4, &kp, &len2, nullptr, 0) != 0 || len2 != sizeof(kp)) return found;
    static Seen seen;
    return seen.remember(xu.cr_pid, kp.ki_start, found);
}

// Is the peer in Capsicum capability mode, as the kernel says? Not what the
// app says about itself (an app that skips cap_enter() could still claim to
// be sandboxed, and was treated as more trusted for staying out). Capability
// mode can't be left, so a true answer stays true for the connection.
inline bool inCapabilityMode(int fd) {
    const pid_t p = pid(fd);
    if (p <= 0) return false;
    struct kinfo_proc kp{};
    size_t len = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, p};
    if (::sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len != sizeof(kp)) return false;
    return (kp.ki_cr_flags & KI_CRF_CAPABILITY_MODE) != 0;
}

// The directory of this process's own executable (with a trailing '/'), or "".
inline const std::string& ownDirectory() {
    static const std::string dir = [] {
        char path[PATH_MAX] = {};
        size_t plen = sizeof(path) - 1;
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
        if (::sysctl(mib, 4, path, &plen, nullptr, 0) != 0) return std::string();
        char real[PATH_MAX];
        std::string p = ::realpath(path, real) ? std::string(real) : std::string(path);
        auto slash = p.rfind('/');
        return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
    }();
    return dir;
}

// Where a program's path really leads ("" where there's none), looked up on the disk once.
// Nearly every request asks who sent it, on the event loop, against several names, and with the
// disk busy or memory short one look-up took up to a second: the whole desktop stood still for
// it (2026-12-26). What was found stays (it's only a path: which file is there now makes no
// difference). What wasn't there is looked for again at once for a program of just that name, as
// one that was installed since is; for any other, which only a link could lead to, once a minute.
class RealPaths {
public:
    using Clock = std::chrono::steady_clock;
    bool leadsTo(const std::string& path, const std::string& exe, Clock::time_point now = Clock::now()) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = known_.find(path);
        if (it != known_.end() && (!it->second.real.empty() || (now - it->second.asked < std::chrono::minutes(1) && name(path) != name(exe))))
            return it->second.real == exe;
        if (it == known_.end() && known_.size() >= 1024) known_.clear();
        char real[PATH_MAX];
        ++looked_up;
        Known& k = known_[path] = {::realpath(path.c_str(), real) ? real : "", now};
        return !k.real.empty() && k.real == exe;
    }
    size_t looked_up = 0;
private:
    static std::string_view name(std::string_view p) { return p.substr(p.rfind('/') + 1); }     // (npos + 1 = 0)
    struct Known { std::string real; Clock::time_point asked; };
    std::mutex mutex_;
    std::map<std::string, Known> known_;
};

// Is `exe` one of the desktop's own binaries named `name`: next to the
// compositor itself (its build folder, such as out/ or out-asan/, or its
// install folder) or installed in /usr/local/bin? Trusting the compositor's
// own folder adds nothing: whoever can write there can already replace the
// compositor. Nothing is looked up relative to the working folder: a live
// desktop installed in root-owned /usr/local/bin must not trust ./out/xshell,
// which the user (and so any process of theirs) can overwrite.
inline bool isBuiltin(const std::string& exe, const std::string& name) {
    if (exe.empty()) return false;
    const std::string& own = ownDirectory();
    for (const std::string& cand : {own.empty() ? std::string() : own + name,
                                    own.empty() ? std::string() : own + name + "_app",
                                    "/usr/local/bin/" + name}) {
        static RealPaths paths;
        if (!cand.empty() && paths.leadsTo(cand, exe)) return true;
    }
    return false;
}

// The peer is one of the given built-in binaries.
inline bool isOneOf(int fd, std::initializer_list<const char*> names) {
    const std::string exe = executable(fd);
    return std::any_of(names.begin(), names.end(), [&](const char* n) { return isBuiltin(exe, n); });
}

}  // namespace fbx::xserver::peer
