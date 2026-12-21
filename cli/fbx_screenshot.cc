// fbx-screenshot — save a PNG of the running desktop's screen and print its path.
//
//   fbx-screenshot [-o FILE.png] [-n OUTPUT]
//
// For developers (and coding agents) working in a terminal: it is off until the
// user turns on Settings > App Permissions, never captures the lock screen or
// the login greeter, and each capture is announced on screen. See the
// compositor's xserver/dev_capture.h.

#include "shared/protocol.h"
#include "xserver/desktop_socket.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace {

int usage() {
    std::fprintf(stderr, "usage: fbx-screenshot [-o FILE.png] [-n OUTPUT]\n");
    return 2;
}

// ~/Pictures/Screenshots/fbx-screenshot-YYYYMMDD-HHMMSS.png
std::string defaultPath() {
    const char* home = std::getenv("HOME");
    std::string dir = std::string(home && *home ? home : "/tmp") + "/Pictures";
    ::mkdir(dir.c_str(), 0755);
    dir += "/Screenshots";
    ::mkdir(dir.c_str(), 0755);
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
    return dir + "/fbx-screenshot-" + stamp + ".png";
}

// The compositor writes the file: it's to be given a whole path.
std::string absolute(const std::string& path) {
    if (!path.empty() && path[0] == '/') return path;
    char cwd[PATH_MAX];
    if (!::getcwd(cwd, sizeof cwd)) return path;
    return std::string(cwd) + "/" + path;
}

}  // namespace

int main(int argc, char** argv) {
    std::string out;
    uint32_t output = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if ((a == "-o" || a == "--output-file") && i + 1 < argc) out = argv[++i];
        else if ((a == "-n" || a == "--output") && i + 1 < argc) output = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else return usage();
    }
    out = absolute(out.empty() ? defaultPath() : out);

    fbx::shared::ScreenshotRequest req{};
    req.output_idx_ = output;
    if (out.size() >= sizeof(req.save_path_)) {
        std::fprintf(stderr, "fbx-screenshot: the path is too long (%zu bytes at most)\n", sizeof(req.save_path_) - 1);
        return 2;
    }
    std::memcpy(req.save_path_, out.c_str(), out.size());

    fbx::shared::XBusMessage msg{};
    msg.magic_ = fbx::shared::XBUS_MAGIC;
    msg.transaction_id_ = static_cast<uint32_t>(::getpid());
    std::strncpy(msg.service_name_, "com.freebsdx.Screenshot", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(fbx::shared::ScreenshotOpcode::Capture);
    std::memcpy(msg.payload_, &req, sizeof(req));

    const std::string sock_path = fbx::xserver::desktopSocket();   // (your own desktop's)
    const char* sock = sock_path.c_str();
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (s < 0) return 1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock, sizeof(addr.sun_path) - 1);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        std::fprintf(stderr, "fbx-screenshot: the desktop isn't running (%s)\n", sock);
        ::close(s);
        return 1;
    }
    if (::send(s, &msg, sizeof msg, MSG_EOR) != static_cast<ssize_t>(sizeof msg)) {
        ::close(s);
        return 1;
    }

    // Its answer (other messages may come first); none in 5 s is a refusal.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    fbx::shared::ScreenshotResponse resp{};
    bool answered = false;
    while (!answered) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        pollfd pfd{s, POLLIN, 0};
        if (left <= 0 || ::poll(&pfd, 1, static_cast<int>(left)) <= 0) break;
        fbx::shared::XBusMessage reply{};
        const ssize_t n = ::recv(s, &reply, sizeof reply, 0);
        if (n <= 0) break;
        if (n == static_cast<ssize_t>(sizeof reply) && reply.magic_ == fbx::shared::XBUS_MAGIC &&
            reply.transaction_id_ == msg.transaction_id_ &&
            std::strncmp(reply.service_name_, msg.service_name_, sizeof(reply.service_name_)) == 0 &&
            reply.opcode_ == msg.opcode_) {
            std::memcpy(&resp, reply.payload_, sizeof(resp));
            resp.path_[sizeof(resp.path_) - 1] = '\0';
            answered = true;
        }
    }
    ::close(s);
    if (!answered) {
        std::fprintf(stderr, "fbx-screenshot: the desktop didn't answer (is this the installed fbx-screenshot,"
                             " next to the running freebsdx?)\n");
        return 1;
    }
    if (!resp.success_) {
        std::fprintf(stderr, "fbx-screenshot: %s\n", resp.path_);
        return 1;
    }
    std::printf("%s\n", resp.path_);
    return 0;
}
