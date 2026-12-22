// xsession — stop or restart the FreeBSD-X desktop from a shell.
//
//   xsession stop       the desktop shuts down (back to the console)
//   xsession restart    it shuts down and fbx-startx starts it again, with
//                          whatever out/ now holds (after a build)
//   xsession sign-out   as the Start menu's Sign Out: your own desktop ends,
//                          and the sign-in screen comes back
//   xsession switch-user   your desktop locks and stays open behind; the
//                          sign-in screen comes, for someone else (or you again)
//   xsession who        whether this desktop can switch user, and how many
//                          others are signed in
//
// Works in a Terminal on the desktop or from the console it was started on. The
// compositor takes this from this binary only (it checks who's asking). Programs
// in the desktop's Terminal end with it: run what should outlive a restart (a long
// job, an assistant) under screen(1) and reattach afterwards (`screen -r`).

#include "shared/protocol.h"
#include "xserver/desktop_socket.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

int main(int argc, char** argv) {
    const std::string_view what = argc == 2 ? argv[1] : "";
    if (what != "stop" && what != "restart" && what != "sign-out" && what != "switch-user" && what != "who") {
        std::fprintf(stderr, "usage: xsession stop|restart|sign-out|switch-user|who\n");
        return 2;
    }
    fbx::shared::XBusMessage msg{};
    msg.magic_ = fbx::shared::XBUS_MAGIC;
    msg.transaction_id_ = 1;
    std::strncpy(msg.service_name_, "com.freebsdx.Session", sizeof(msg.service_name_) - 1);
    using Op = fbx::shared::DesktopSessionOpcode;
    msg.opcode_ = static_cast<uint32_t>(what == "restart" ? Op::Restart : what == "sign-out" ? Op::SignOut :
                                        what == "switch-user" ? Op::SwitchUser : what == "who" ? Op::Info : Op::Stop);

    const std::string sock_path = fbx::xserver::desktopSocket();   // (your own desktop's)
    const char* path = sock_path.c_str();
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (s < 0) return 1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
        std::fprintf(stderr, "xsession: the desktop isn't running (%s)\n", path);
        ::close(s);
        return 1;
    }
    if (::send(s, &msg, sizeof msg, MSG_EOR) != static_cast<ssize_t>(sizeof msg)) {
        ::close(s);
        return 1;
    }
    // The answer comes before it ends; none (in 3 s) is a refusal.
    pollfd pfd{s, POLLIN, 0};
    fbx::shared::XBusMessage reply{};
    const bool answered = ::poll(&pfd, 1, 3000) > 0 && ::recv(s, &reply, sizeof reply, 0) == static_cast<ssize_t>(sizeof reply) &&
                          reply.transaction_id_ == msg.transaction_id_;
    ::close(s);
    if (!answered) {
        std::fprintf(stderr, "xsession: the desktop didn't take it (is this out/xsession?)\n");
        return 1;
    }
    if (what == "who") {
        fbx::shared::DesktopSessionInfo info{};
        std::memcpy(&info, reply.payload_, sizeof(info));
        std::printf("Switch user: %s\nOthers signed in: %u\n", info.can_switch_ ? "yes" : "no", info.others_);
        return 0;
    }
    std::printf("%s\n", what == "restart" ? "Restarting the desktop..." : what == "sign-out" ? "Signing out..." :
                        what == "switch-user" ? "Switching user..." : "Stopping the desktop...");
    return 0;
}
