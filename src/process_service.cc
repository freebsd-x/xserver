#include "xserver/process_service.h"
#include "xserver/proc_list.h"
#include "xserver/proc_enum.h"
#include "shared/logger.h"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <vector>

#include <unistd.h>

namespace fbx::xserver {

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
    case O::Kill: {
        shared::ProcessKillRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        int sig = (req.signal_ == 9) ? SIGKILL : SIGTERM;
        const char* why = "";
        if (req.pid_ <= 1 || req.pid_ > static_cast<uint32_t>(INT_MAX)) {   // above: a process group
            why = "That process can't be ended.";
        } else if (static_cast<pid_t>(req.pid_) == ::getpid()) {
            why = "That's the desktop itself. Log out instead.";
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
        res.ok_ = *why == '\0' ? 1u : 0u;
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
