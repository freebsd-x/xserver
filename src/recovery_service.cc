#include "xserver/recovery_service.h"
#include "xserver/install_run.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/recovery_plan.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <strings.h>

namespace fbx::xserver {
namespace {

using Clock = std::chrono::steady_clock;
std::atomic<int64_t> g_started{0};      // when this desktop started the last one (steady, ns); 0: none

int64_t nowNs() noexcept { return Clock::now().time_since_epoch().count(); }

// What the helper wrote. (FBX_RECOVERY_DIR: tests, a made-up one's.)
std::string said(const char* name) {
    const char* d = std::getenv("FBX_RECOVERY_DIR");
    std::ifstream f(std::string(d && *d == '/' ? d : "/var/run") + "/" + name);
    return {std::istreambuf_iterator<char>(f), {}};
}

template <size_t N> void put(char (&to)[N], std::string_view s) noexcept {
    std::memset(to, 0, N);
    std::memcpy(to, s.data(), std::min(s.size(), N - 1));
}
template <size_t N> std::string_view str(const char (&s)[N]) noexcept { return {s, ::strnlen(s, N)}; }
void wipe(std::string& s) noexcept { ::explicit_bzero(s.data(), s.size()); s.clear(); }

template <typename T> void reply(const shared::XBusMessage& msg, IpcSocket& client, const T& t) noexcept {
    shared::XBusMessage r{};
    std::memcpy(r.service_name_, msg.service_name_, sizeof(r.service_name_));
    r.opcode_ = msg.opcode_;
    r.transaction_id_ = msg.transaction_id_;
    std::memcpy(r.payload_, &t, sizeof(t));
    (void)client.sendMessage({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
}

void answer(const shared::XBusMessage& msg, IpcSocket& client, int rc) noexcept {
    shared::InstallResult r{};
    r.ok_ = rc == 0;
    const char* why = "";
    switch (rc) {
    case 0:                   break;
    case kBrokerUnreachable:  why = kNoRootHelper; break;
    case kNeedsAdministrator: why = "Only an administrator can use Recovery."; break;
    case -EACCES:             why = "That password isn't right"; break;
    case -EBUSY: case -EAGAIN: why = "Recovery is busy. Try again in a moment."; break;
    case -ENOENT:             why = "The system on the disk can't be read"; break;
    case -EPERM:              why = "This computer didn't start from its recovery partition."; break;
    default:                  why = "Recovery couldn't be started."; break;
    }
    put(r.why_, why);
    reply(msg, client, r);
}

shared::RecoveryRow row(uint32_t index) {
    using K = shared::RecoveryRowKind;
    const auto rows = recovery::readRows(said("freebsdx-recovery.list"));
    shared::RecoveryRow r{};
    r.count_ = static_cast<uint32_t>(rows.size());
    r.index_ = index;
    if (index >= rows.size()) return r;
    const auto& w = rows[index];
    r.kind_ = static_cast<uint32_t>(w.kind == "admin" ? K::Admin : w.kind == "person" ? K::Person : w.kind == "now" ? K::EnvNow : w.kind == "locked" ? K::Locked : w.kind == "fresh" ? K::Fresh : K::Env);
    put(r.name_, w.name);
    put(r.full_name_, w.full_name);
    return r;
}

shared::InstallProgress progress() {
    using S = shared::InstallState;
    const auto r = install::readStatus(said("freebsdx-recovery"));
    shared::InstallProgress p{};
    const auto failed = [&](const char* why) { p.state_ = static_cast<uint32_t>(S::Failed); put(p.error_, why); };
    if (!r) {
        const int64_t at = g_started.load();
        if (at == 0) p.state_ = static_cast<uint32_t>(S::Idle);
        else if (nowNs() - at < std::chrono::nanoseconds(std::chrono::seconds(10)).count()) p.state_ = static_cast<uint32_t>(S::Running);
        else failed("Recovery ended before it did anything.");
        return p;
    }
    p.percent_ = static_cast<uint32_t>(r->status.percent);
    p.state_ = static_cast<uint32_t>(r->status.state) + 1;      // (Idle comes first)
    put(p.say_, r->status.say);
    put(p.error_, r->status.error);
    // Says it's going on, and is gone: something ended it.
    if (r->status.state == install::Status::State::Running && r->pid > 0 && ::kill(static_cast<pid_t>(r->pid), 0) != 0 && errno == ESRCH)
        failed("Recovery was interrupted.");
    return p;
}

int start(const shared::RecoveryAsk& a) {
    using W = shared::RecoveryWhat;
    std::string ask;
    ask.reserve(512);                               // (never moved: no copy left behind)
    const auto line = [&](const char* name, std::string_view v) { ask.append(name).append("=").append(v).append("\n"); };
    switch (static_cast<W>(a.what_)) {
    case W::GoBack:    line("what", "goback"); line("env", str(a.name_)); break;
    case W::Reinstall: line("what", "reinstall"); break;
    case W::Reset:     line("what", "reset"); break;
    case W::Erase:     line("what", "erase"); if (str(a.name_) == "quick") line("quick", "1"); break;
    case W::Check:     line("what", "check"); break;
    case W::Password:  line("what", "password"); line("login", str(a.name_)); line("password_hash", str(a.hash_)); break;
    case W::Copy:      line("what", "copy"); line("login", str(a.name_)); line("to", str(a.hash_)); break;
    default:           return -EINVAL;
    }
    const int rc = privops::validateOp(privops::kRecoveryStart, ask) ? runPrivilegedOp(privops::kRecoveryStart, ask) : -EINVAL;
    wipe(ask);
    if (rc == 0) g_started = nowNs();
    return rc;
}

}  // namespace

void RecoveryService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::RecoveryOpcode;
    try {
        switch (static_cast<O>(msg.opcode_)) {
        case O::Look: answer(msg, *client, runPrivilegedOp(privops::kRecoveryLook, "1")); break;
        case O::OpenDisk: {
            shared::RecoveryKey k{};
            std::memcpy(&k, msg.payload_, sizeof(k));
            std::string key;
            key.reserve(sizeof(k));
            key.append(str(k.password_));
            ::explicit_bzero(&k, sizeof(k));
            const int rc = privops::validateOp(privops::kRecoveryDisk, key) ? runPrivilegedOp(privops::kRecoveryDisk, key) : -EACCES;
            wipe(key);
            answer(msg, *client, rc);
            break;
        }
        case O::Unlock: {
            shared::RecoveryKey k{};
            std::memcpy(&k, msg.payload_, sizeof(k));
            std::string key;
            key.reserve(sizeof(k) + 1);
            key.append(str(k.login_)).append("\n").append(str(k.password_));
            ::explicit_bzero(&k, sizeof(k));
            const int rc = privops::validateOp(privops::kRecoveryUnlock, key) ? runPrivilegedOp(privops::kRecoveryUnlock, key) : -EACCES;
            wipe(key);
            answer(msg, *client, rc);
            break;
        }
        case O::Row: {
            uint32_t index = 0;
            std::memcpy(&index, msg.payload_, sizeof(index));
            reply(msg, *client, row(index));
            break;
        }
        case O::Start: {
            shared::RecoveryAsk a{};
            std::memcpy(&a, msg.payload_, sizeof(a));
            const int rc = start(a);
            ::explicit_bzero(&a, sizeof(a));
            answer(msg, *client, rc);
            break;
        }
        case O::GetProgress: reply(msg, *client, progress()); break;
        case O::Cancel:      (void)runPrivilegedOp(privops::kRecoveryCancel, "1"); break;
        }
    } catch (...) {
        // (No memory: no answer.)
    }
}

}  // namespace fbx::xserver
