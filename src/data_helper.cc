#include "xserver/data_helper.h"
#include "shared/logger.h"
#include "xserver/helper_road.h"
#include "xserver/peer_identity.h"
#include "xserver/spawn_util.h"
#include "xserver/xbus_reply.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <cerrno>

namespace fbx::xserver {

namespace {

HelperRoad* g_road = nullptr;                             // (for good: other threads may flush as we end)
EventLoop*  g_loop = nullptr;
pid_t       g_pid  = -1;

UniqueFd startHelper() {
    int p[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p) != 0) return {};
    UniqueFd ours(p[0]), its(p[1]);
    if (const int up = ::fcntl(its.get(), F_DUPFD_CLOEXEC, 10); up >= 0) its = UniqueFd(up);   // (past those it's put at)
    (void)::fcntl(ours.get(), F_SETFL, O_NONBLOCK);
    spawn::Options o;
    o.third_fd  = its.get();
    o.new_group = true;                                   // (what ends the desktop's programs lets it finish writing)
    const auto path = spawn::firstExecutable({peer::ownDirectory() + "xdata"});
    g_pid = spawn::start(path, "xdata", {}, o);
    if (g_pid <= 0) {
        LOG_ERROR("The data helper ({}xdata) couldn't be started", peer::ownDirectory());
        return {};
    }
    LOG_INFO("The data helper runs ({})", g_pid);
    return ours;
}

}  // namespace

void DataHelper::init(EventLoop* loop) noexcept {
    g_loop = loop;
    g_road = new HelperRoad({"com.freebsdx.Notes", "com.freebsdx.WebData", "com.freebsdx.WakeOnLan", "com.freebsdx.CrashReporter",
                             "com.freebsdx.EnvVars", "com.freebsdx.SshKeys", "com.freebsdx.TextReplacement"}, {
        .start     = startHelper,
        .watch     = [](int fd) { (void)g_loop->addFd(fd, [] { g_road->readable(); }); },
        .unwatch   = [](int fd) { g_loop->removeFd(fd); },
        .broadcast = [](const shared::XBusMessage& m) { BroadcastXBusMessage(m); },
        .tell      = [](svc::Told t) { svc::tell(std::move(t)); },
        .ended     = [] {
            // Whoever shows any of it asks for it again (which starts it again).
            svc::broadcast<char>("com.freebsdx.Notes", static_cast<uint32_t>(shared::NotesOpcode::NoteChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.WebData", static_cast<uint32_t>(shared::WebDataOpcode::Changed), nullptr);
            svc::broadcast<char>("com.freebsdx.EnvVars", static_cast<uint32_t>(shared::EnvVarOpcode::EnvChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.SshKeys", static_cast<uint32_t>(shared::SshKeyOpcode::KeysChanged), nullptr);
            svc::broadcast<char>("com.freebsdx.TextReplacement", static_cast<uint32_t>(shared::TextReplacementOpcode::ShortcutsChanged), nullptr);
            if (g_pid <= 0) return;
            // It hung up: gone, or of no use. (Its number may be another's by now, if it was waited for.)
            if (::waitpid(g_pid, nullptr, WNOHANG) == 0) {
                (void)::kill(g_pid, SIGKILL);
                while (::waitpid(g_pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
            g_pid = -1;
        },
        .gave_up   = [] {
            LOG_ERROR("The data helper ended three times in a minute; not started again for a while");
            svc::tellUser("Desktop", "Your notes and bookmarks can't be reached", "Try again in a minute. If it goes on, restart the computer.");
        },
    });
}

void DataHelper::handleMessage(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept {
    if (g_road) g_road->ask(msg, client, std::move(fd));
}
void DataHelper::tick() noexcept { if (g_road) g_road->tick(); }
void DataHelper::reread(const std::string& app) noexcept { if (g_road) g_road->reread(app); }
bool DataHelper::flush(int milliseconds) noexcept { return !g_road || g_road->flush(milliseconds); }

}  // namespace fbx::xserver
