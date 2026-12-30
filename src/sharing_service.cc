#include "xserver/sharing_service.h"
#include "shared/logger.h"
#include "xserver/aside.h"
#include "xserver/ipc_socket.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/share_listener.h"
#include "xserver/wire_string.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <pwd.h>
#include <unistd.h>

namespace fbx::xserver {
namespace {

using Op = shared::SharingOpcode;
namespace sh = sharing;
constexpr const char* kName = "com.freebsdx.Sharing";

std::mutex g_mu;                       // (one change at a time: each is the whole list again)
std::string g_file = [] {   // (tests: their own, as xsessiond's XSESSIOND_SHARING; only what's read moves)
    const char* t = std::getenv("FBX_TEST_SHARING");
    return t && t[0] == '/' ? std::string(t) : std::string(sh::kSharingFile);
}();

std::string file() {
    std::lock_guard lk(g_mu);
    return g_file;
}

sh::Config now() {
    const int fd = ::open(file().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return {};
    std::string text;
    char b[4096];
    ssize_t n;
    while ((n = ::read(fd, b, sizeof b)) > 0 && text.size() < (1u << 20)) text.append(b, static_cast<size_t>(n));
    ::close(fd);
    return sh::parseConfig(text);
}

// The real path of the home folder (/home is a link to /usr/home on many FreeBSD systems): the
// person's own $HOME, as Files has it; xsessiond checks again against their account's.
std::string home() {
    const char* h = std::getenv("HOME");
    const passwd* pw = h && h[0] == '/' ? nullptr : ::getpwuid(::getuid());
    const char* at = h && h[0] == '/' ? h : pw && pw->pw_dir ? pw->pw_dir : nullptr;
    char real[PATH_MAX];
    return at && ::realpath(at, real) ? real : "";
}

template <size_t N>
void put(char (&field)[N], const std::string& s) {
    size_t size = std::min(s.size(), N - 1);
    while (size > 0 && size < s.size() && (s[size] & 0xC0) == 0x80) --size;   // (whole characters)
    std::memcpy(field, s.data(), size);
    field[size] = '\0';
}

template <typename T>
void reply(IpcSocket& to, uint32_t tid, Op op, const T& payload) {
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    static_assert(sizeof(payload) <= sizeof(m.payload_));
    std::memcpy(m.payload_, &payload, sizeof(payload));
    (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

// The caller's shares: theirs when the list is (none while it's someone else's).
std::vector<sh::Shared> mine(const sh::Config& c) {
    return c.owner == ::getuid() ? c.shares : std::vector<sh::Shared>{};
}

void list(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg) {
    uint32_t index = 0;
    std::memcpy(&index, msg.payload_, sizeof(index));
    const sh::Config c = now();
    const auto shares = mine(c);
    shared::SharingEntry e{};
    e.total_ = static_cast<uint8_t>(shares.size());
    e.others_ = sh::on(c) && c.owner != ::getuid();
    e.result_ = index < shares.size() ? 0 : -ENOENT;
    if (index < shares.size()) {
        put(e.name_, shares[index].name);
        put(e.path_, shares[index].path);
        e.writable_ = shares[index].writable;
        e.mine_ = shares[index].mine;
    }
    reply(*client, msg.transaction_id_, Op::List, e);
}

int32_t change(const shared::XBusMessage& msg, bool stop) {
    shared::SharingFolder f{};
    std::memcpy(&f, msg.payload_, sizeof(f));
    const std::string name = wireString(f.name_);
    std::string path = wireString(f.path_);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    const sh::Config c = now();
    if (sh::on(c) && c.owner != ::getuid()) return -EBUSY;
    auto shares = mine(c);
    const auto same_name = [&](const sh::Shared& s) { return ::strcasecmp(s.name.c_str(), name.c_str()) == 0; };
    if (stop) {
        const auto before = shares.size();
        std::erase_if(shares, same_name);
        if (shares.size() == before) return -ENOENT;
    } else {
        if (!sh::goodShareName(name) || name.size() > sh::kMostName || path.size() > sh::kMostPath) return -EINVAL;
        char real[PATH_MAX];
        if (!::realpath(path.c_str(), real)) return -EINVAL;
        path = real;                                       // (where it really is: kept so)
        if (!sh::shareablePath(path, home())) return -EINVAL;
        const auto at = std::find_if(shares.begin(), shares.end(), [&](const sh::Shared& s) { return s.path == path; });
        if (std::any_of(shares.begin(), shares.end(), [&](const sh::Shared& s) { return same_name(s) && s.path != path; }))
            return -EEXIST;
        if (at != shares.end()) { at->name = name; at->writable = f.writable_ != 0; at->mine = f.mine_ != 0; }
        else if (shares.size() >= sh::kMostShares) return -ENOSPC;
        else shares.push_back({name, path, f.writable_ != 0, f.mine_ != 0});
    }
    const int32_t r = runPrivilegedOp(privops::kSharingSet, sh::sharesText(shares));
    LOG_INFO("SharingService: {} {} shared folder(s): {}", stop ? "stop," : "share,", shares.size(), r);
    return r;
}

}  // namespace

void SharingService::useFile(std::string path) {
    std::lock_guard lk(g_mu);
    g_file = std::move(path);
}

void SharingService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    try {
        switch (static_cast<Op>(msg.opcode_)) {
        case Op::List: aside([client, msg] { list(client, msg); }); break;
        case Op::Share:
        case Op::Stop:
            aside([client, msg] {
                static std::mutex one;
                std::lock_guard lk(one);
                shared::SharingResult r{};
                r.result_ = change(msg, static_cast<Op>(msg.opcode_) == Op::Stop);
                reply(*client, msg.transaction_id_, static_cast<Op>(msg.opcode_), r);
            });
            break;
        default: LOG_WARN("SharingService: unknown request {}", msg.opcode_); break;
        }
    } catch (const std::exception& e) {
        LOG_WARN("SharingService: {}", e.what());
    }
}

}  // namespace fbx::xserver
