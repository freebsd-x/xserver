#include "xserver/process_service.h"
#include "xserver/proc_list.h"
#include "xserver/proc_enum.h"
#include "xserver/load_figures.h"
#include "xserver/mime_service.h"
#include "shared/logger.h"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <unistd.h>

namespace fbx::xserver {

namespace {

std::string programPath(pid_t pid) {
    const int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, pid};
    char path[PATH_MAX];
    size_t n = sizeof(path);
    return ::sysctl(mib, 4, path, &n, nullptr, 0) == 0 && n > 0 ? std::string(path, ::strnlen(path, n)) : std::string();
}

// The desktop's apps by the names the user knows them by. By where the program is as
// well: the user's own "notes" isn't Notes.
void nameApps(std::vector<shared::ProcessEntry>& all) {
    static const std::string ours = [] { const std::string p = programPath(::getpid()); return p.substr(0, p.rfind('/') + 1); }();
    for (auto& e : all) {
        if (!e.mine_) continue;
        const std::string name = MimeService::nameOfProgram(e.name_);
        if (name.empty()) continue;
        const std::string path = programPath(static_cast<pid_t>(e.pid_));
        if ((ours.empty() || path != ours + e.name_) && path.find(".xapp/") == std::string::npos) continue;
        std::memset(e.name_, 0, sizeof(e.name_));
        std::strncpy(e.name_, name.c_str(), sizeof(e.name_) - 1);
        e.app_ = 1;
    }
}

}  // namespace

shared::SystemLoad ProcessService::load() noexcept {
    shared::SystemLoad l{};
    timespec now{};
    ::clock_gettime(CLOCK_UPTIME, &now);
    l.at_ms_ = static_cast<uint64_t>(now.tv_sec) * 1000 + static_cast<uint64_t>(now.tv_nsec) / 1000000;
    const auto cpu = xserver::load::processor(), disk = xserver::load::disks(), net = xserver::load::network(), mem = xserver::load::memory();
    l.cpu_busy_ = cpu.a;   l.cpu_all_ = cpu.b;
    l.disk_read_ = disk.a; l.disk_written_ = disk.b;
    l.net_in_ = net.a;     l.net_out_ = net.b;
    l.mem_used_ = mem.a;   l.mem_all_ = mem.b;
    return l;
}

void ProcessService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ProcessOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListTop: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        // One look at the processes for all the pages of a list: looked at again for
        // each page, the order changed under way (some twice, some left out).
        static std::weak_ptr<IpcSocket> whose;
        static std::vector<shared::ProcessEntry> procs;
        if (page == 0 || whose.lock() != client) {
            procs = proc::enumerateProcesses();
            proc::sortByCpuDesc(procs);
            nameApps(procs);
            whose = client;
        }
        shared::ProcessPage pg = proc::buildPage(procs, page);

        shared::XBusMessage reply{};
        reply.transaction_id_ = msg.transaction_id_;
        std::strncpy(reply.service_name_, "com.freebsdx.Process",
                     sizeof(reply.service_name_) - 1);
        reply.opcode_ = static_cast<uint32_t>(O::ListTop);
        std::memcpy(reply.payload_, &pg, sizeof(pg));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    case O::GetLoad: {
        const shared::SystemLoad l = load();
        shared::XBusMessage reply{};
        reply.transaction_id_ = msg.transaction_id_;
        std::strncpy(reply.service_name_, "com.freebsdx.Process", sizeof(reply.service_name_) - 1);
        reply.opcode_ = msg.opcode_;
        std::memcpy(reply.payload_, &l, sizeof(l));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    case O::Kill: {
        shared::ProcessKillRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        int sig = (req.signal_ == 9) ? SIGKILL : SIGTERM;
        const char* why = "";
        bool asked = false;
        if (req.pid_ <= 1 || req.pid_ > static_cast<uint32_t>(INT_MAX)) {   // above: a process group
            why = "That process can't be ended.";
        } else if (static_cast<pid_t>(req.pid_) == ::getpid()) {
            why = "That's the desktop itself. Log out instead.";
        } else if (sig == SIGTERM && asker_ && asker_(static_cast<pid_t>(req.pid_))) {
            LOG_INFO("ProcessService: pid {} asked to close", req.pid_);
            asked = true;
        } else if (::kill(static_cast<pid_t>(req.pid_), sig) == 0) {
            LOG_INFO("ProcessService: signalled pid {} ({})", req.pid_, sig);
        } else {
            const int err = errno;
            why = err == ESRCH ? "It has ended already."
                : err == EPERM ? "It belongs to the system or another user, so it can't be ended from here."
                               : "It couldn't be ended.";
            LOG_WARN("ProcessService: cannot signal pid {} ({})", req.pid_, err);
        }
        shared::ProcessKillResult res{};
        res.ok_ = *why != '\0' ? 0u : asked ? 2u : 1u;
        std::strncpy(res.message_, why, sizeof(res.message_) - 1);
        shared::XBusMessage ack{};
        ack.transaction_id_ = msg.transaction_id_;
        std::strncpy(ack.service_name_, "com.freebsdx.Process",
                     sizeof(ack.service_name_) - 1);
        ack.opcode_ = static_cast<uint32_t>(O::Kill);
        std::memcpy(ack.payload_, &res, sizeof(res));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&ack), sizeof(ack)});
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
