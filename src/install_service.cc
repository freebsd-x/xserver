#include "xserver/install_service.h"
#include "xserver/install_run.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/async_shell.h"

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

// (Tests: a made-up helper and its report.)
const char* or_(const char* env, const char* usual) { const char* v = std::getenv(env); return v && *v == '/' ? v : usual; }

std::weak_ptr<IpcSocket> g_from;        // whose answers those are
std::string g_answers;
std::atomic<Clock::rep> g_going{0};     // when it was last seen going on (0: it isn't)
Clock::time_point g_started{};          // the last one this desktop started

template <size_t N> void put(char (&to)[N], std::string_view s) noexcept {
    std::memset(to, 0, N);
    std::memcpy(to, s.data(), std::min(s.size(), N - 1));
}
template <size_t N> std::string_view str(const char (&s)[N]) noexcept { return {s, ::strnlen(s, N)}; }

void forget() noexcept {
    ::explicit_bzero(g_answers.data(), g_answers.size());
    g_answers.clear();
}

template <typename T> void reply(const shared::XBusMessage& msg, IpcSocket& client, const T& t) noexcept {
    shared::XBusMessage r = msg;
    std::memset(r.payload_, 0, sizeof(r.payload_));
    std::memcpy(r.payload_, &t, sizeof(t));
    (void)client.sendSurely({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
}

shared::InstallDiskPage diskPage(uint32_t index) {
    // Each page from one look: the first asks, the rest are of the same list.
    static install::DiskList list;
    if (index == 0) list = install::readDisks(spawnArgvCapture({or_("FBX_INSTALL_HELPER", "/usr/local/libexec/xinstalld"), "disks"}, {.timeout_sec = 10}));
    shared::InstallDiskPage p{};
    p.can_install_ = list.live && !list.bios;
    p.bios_ = list.live && list.bios;
    p.count_ = static_cast<uint32_t>(list.disks.size());
    p.index_ = index;
    if (index < list.disks.size()) {
        const auto& d = list.disks[index];
        p.bytes_ = d.bytes;
        put(p.name_, d.name);
        put(p.why_not_, d.why_not);
        put(p.model_, d.model);
        put(p.serial_, d.serial);
    }
    return p;
}

shared::InstallProgress progress() {
    std::ifstream f(or_("FBX_INSTALL_STATUS", "/var/run/freebsdx-install"));
    const std::string text{std::istreambuf_iterator<char>(f), {}};
    const auto r = install::readStatus(text);
    shared::InstallProgress p{};
    p.state_ = static_cast<uint32_t>(shared::InstallState::Idle);
    const bool just = g_started != Clock::time_point{} && Clock::now() - g_started < std::chrono::seconds(10);
    if (!r) {
        // Started, and it hasn't said anything yet; or it never will.
        if (just) p.state_ = static_cast<uint32_t>(shared::InstallState::Running);
        else if (g_started != Clock::time_point{}) {
            p.state_ = static_cast<uint32_t>(shared::InstallState::Failed);
            put(p.error_, "The installer ended before it did anything.");
        }
        return p;
    }
    p.percent_ = static_cast<uint32_t>(r->status.percent);
    p.state_ = static_cast<uint32_t>(r->status.state) + 1;      // (Idle comes first)
    put(p.say_, r->status.say);
    put(p.error_, r->status.error);
    // Says it's going on, and is gone: something ended it.
    if (r->status.state == install::Status::State::Running && r->pid > 0 &&
        ::kill(static_cast<pid_t>(r->pid), 0) != 0 && errno == ESRCH) {
        p.state_ = static_cast<uint32_t>(shared::InstallState::Failed);
        put(p.error_, "The installer was interrupted.");
    }
    g_going = p.state_ == static_cast<uint32_t>(shared::InstallState::Running) ? Clock::now().time_since_epoch().count() : 0;
    return p;
}

// The end of the helper's log. (It has no secret in it: install_run_test, e2e installer.)
shared::InstallLogLine logLine(const shared::InstallLogAsk& ask) {
    static std::vector<std::string> lines;
    if (ask.index_ == 0) {
        std::ifstream f(or_("FBX_INSTALL_LOG", "/var/log/freebsdx-install.log"), std::ios::binary);
        constexpr std::streamoff kEnd = 64 * 1024;
        f.seekg(0, std::ios::end);
        const std::streamoff size = f.tellg(), from = std::max<std::streamoff>(0, size - kEnd);
        f.seekg(from);
        std::string text{std::istreambuf_iterator<char>(f), {}};
        if (from > 0) text.erase(0, text.find('\n') + 1);      // (begun in the middle of one)
        lines = install::lastLines(text, std::min(ask.last_, 200u));
    }
    shared::InstallLogLine l{};
    l.count_ = static_cast<uint32_t>(lines.size());
    l.index_ = ask.index_;
    if (ask.index_ < lines.size()) put(l.text_, lines[ask.index_]);
    return l;
}

const char* whyNotStarted(int rc) noexcept {
    switch (rc) {
    case 0:                   return "";
    case kBrokerUnreachable:  return kNoRootHelper;
    case kNeedsAdministrator: return "Only an administrator can install.";
    case -EBUSY:              return "It's being installed already.";
    case -EPERM:              return "This isn't the live USB stick.";
    case -EINVAL:             return "Something on the pages before isn't right.";
    default:                  return "The installer couldn't be started.";
    }
}

}  // namespace

bool InstallService::going() noexcept {
    const auto at = g_going.load();
    return at != 0 && Clock::now().time_since_epoch() - Clock::duration(at) < std::chrono::seconds(30);
}

void InstallService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::InstallOpcode;
    try {
        switch (static_cast<O>(msg.opcode_)) {
        case O::ListDisks: {
            uint32_t index = 0;
            std::memcpy(&index, msg.payload_, sizeof(index));
            reply(msg, *client, diskPage(index));
            break;
        }
        case O::Answer: {
            shared::InstallAnswer a{};
            std::memcpy(&a, msg.payload_, sizeof(a));
            if (g_from.lock() != client) { forget(); g_from = client; }
            // One a line: an answer with a line end in it would be two. Refused whole by Start.
            g_answers.reserve(2048);                       // (never moved: no copy left behind)
            if (g_answers.size() + sizeof(a) < 2048) {
                g_answers.append(str(a.name_)).append("=");
                for (const char c : str(a.value_)) g_answers += c == '\n' ? '\r' : c;
                g_answers += '\n';
            }
            ::explicit_bzero(&a, sizeof(a));
            break;
        }
        case O::Start: {
            int rc = -EINVAL;
            if (g_from.lock() == client && privops::validateOp(privops::kInstallStart, g_answers))
                rc = runPrivilegedOp(privops::kInstallStart, g_answers);
            forget();
            g_from.reset();
            if (rc == 0) g_started = Clock::now();
            shared::InstallResult r{};
            r.ok_ = rc == 0;
            put(r.why_, whyNotStarted(rc));
            reply(msg, *client, r);
            break;
        }
        case O::FirstPerson: {
            int rc = -EINVAL;
            if (g_from.lock() == client && privops::validateOp(privops::kFirstPerson, g_answers))
                rc = runPrivilegedOp(privops::kFirstPerson, g_answers);
            forget();
            g_from.reset();
            shared::InstallResult r{};
            r.ok_ = rc == 0;
            put(r.why_, rc == 0 ? "" : rc == kBrokerUnreachable ? kNoRootHelper : rc == -EINVAL ? "Something on the pages before isn't right."
                                     : "It couldn't be set up. Try again.");
            reply(msg, *client, r);
            break;
        }
        case O::GetProgress: reply(msg, *client, progress()); break;
        case O::Log: {
            shared::InstallLogAsk ask{};
            std::memcpy(&ask, msg.payload_, sizeof(ask));
            reply(msg, *client, logLine(ask));
            break;
        }
        case O::Cancel:      (void)runPrivilegedOp(privops::kInstallCancel, "1"); break;
        }
    } catch (...) {
        // (No memory: no answer.)
    }
}

}  // namespace fbx::xserver
