#pragma once

#include "shared/protocol.h"

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <pwd.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

// Shared KERN_PROC process enumeration for the services that rank processes
// (Process, BatteryDrain, Energy). Inline (does sysctl — include only from .cc)
// and kept separate from the pure proc_list.h so unit tests of that header pull
// no syscalls. Returns ProcessEntry{name,pid,cpu_pct10,rss_kb,user,state}; consumers use
// whatever fields they need.
namespace fbx::xserver::proc {

inline std::vector<shared::ProcessEntry> enumerateProcesses() {
    std::vector<shared::ProcessEntry> out;
    // KERN_PROC_PROC: one entry a process, its threads' CPU added up (KERN_PROC_ALL
    // has one a thread). It takes no argument, so the mib is length 3 (a 4th
    // element yields ENOTDIR — a bug that silently emptied earlier callers).
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
    size_t len = 0;
    if (sysctl(mib, 3, nullptr, &len, nullptr, 0) != 0) return out;
    std::vector<struct kinfo_proc> kp(len / sizeof(struct kinfo_proc) + 16);
    len = kp.size() * sizeof(struct kinfo_proc);
    if (sysctl(mib, 3, kp.data(), &len, nullptr, 0) != 0) return out;

    size_t count = len / sizeof(struct kinfo_proc);
    long pagesize = ::getpagesize();
    std::map<uid_t, std::string> users;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const struct kinfo_proc& k = kp[i];
        if (k.ki_stat == SZOMB) continue;
        // The kernel's idle threads: what the CPU does when nothing runs, not a load.
        if ((k.ki_flag & P_KPROC) != 0 && std::strcmp(k.ki_comm, "idle") == 0) continue;
        shared::ProcessEntry e{};
        std::strncpy(e.name_, k.ki_comm, sizeof(e.name_) - 1);
        e.pid_       = static_cast<uint32_t>(k.ki_pid);
        e.cpu_pct10_ = static_cast<uint32_t>(
            static_cast<uint64_t>(k.ki_pctcpu) * 1000 / FSCALE);   // CPU% ×10
        e.rss_kb_    = static_cast<uint32_t>(
            static_cast<uint64_t>(k.ki_rssize) * pagesize / 1024);
        e.state_     = static_cast<uint8_t>(k.ki_stat);
        e.mine_      = k.ki_uid == ::getuid() ? 1 : 0;
        auto [it, fresh] = users.try_emplace(k.ki_uid);
        if (fresh) {
            const struct passwd* pw = ::getpwuid(k.ki_uid);
            it->second = pw ? std::string(pw->pw_name) : std::to_string(k.ki_uid);
        }
        std::strncpy(e.user_, it->second.c_str(), sizeof(e.user_) - 1);
        out.push_back(e);
    }
    return out;
}

}  // namespace fbx::xserver::proc
