#include "xserver/sticks_service.h"

#include "shared/logger.h"
#include "shared/personal_data.h"
#include "xserver/async_shell.h"
#include "xserver/config_service.h"
#include "xserver/file_ops.h"
#include "xserver/geom_parse.h"
#include "xserver/headless_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/lock_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/stick_list.h"
#include "xserver/unique_fd.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);
bool SendToShell(const shared::XBusMessage&);

namespace {

using shared::StickOpcode;
using sticks::Volume;
constexpr const char* kName = "com.freebsdx.Sticks";

struct Stick {
    Volume      is;
    std::string path;                  // where it's open
    bool        unreadable = false;
};

std::string readSysctl(const char* name) {
    size_t len = 0;
    if (::sysctlbyname(name, nullptr, &len, nullptr, 0) != 0) return {};
    std::string out(len + 4096, '\0');                             // (it may have grown meanwhile)
    len = out.size();
    if (::sysctlbyname(name, out.data(), &len, nullptr, 0) != 0) return {};
    out.resize(::strnlen(out.data(), len));
    return out;
}

// The computer's own disks, or a test's.
struct Source {
    std::string test;                  // the test's folder; empty: the real ones

    [[nodiscard]] std::vector<sticks::Device> devices() const {
        std::vector<sticks::Device> out;
        for (int i = 0; i < 64; ++i) {
            const std::string at = "dev.umass." + std::to_string(i) + ".";
            const std::string address = sticks::addressOf(readSysctl((at + "%location").c_str()));
            if (!address.empty()) out.push_back({address, sticks::serialOf(readSysctl((at + "%pnpinfo").c_str()))});
        }
        return out;
    }
    [[nodiscard]] std::vector<Volume> volumes() const {
        if (test.empty()) {
            const std::string all = readSysctl("kern.geom.conftxt");
            return sticks::volumes(all, all.find(" DISK da") != std::string::npos && !devices().empty());
        }
        std::ifstream f(test + "/conftxt");
        std::stringstream s;
        s << f.rdbuf();
        return sticks::volumes(s.str(), true);
    }
    // What's mounted: from (without /dev/) → where.
    [[nodiscard]] std::map<std::string, std::string> mounted() const {
        std::map<std::string, std::string> out;
        if (!test.empty()) {
            for (const auto& v : volumes()) if (has("open-" + v.dev)) out[v.dev] = test + "/" + v.dev;
            return out;
        }
        int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
        std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 8);
        n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
        for (int i = 0; i < n; ++i) {
            const std::string_view from = all[static_cast<size_t>(i)].f_mntfromname;
            if (from.starts_with("/dev/")) out[std::string(from.substr(5))] = all[static_cast<size_t>(i)].f_mntonname;
        }
        return out;
    }
    [[nodiscard]] bool has(const std::string& name) const { return ::access((test + "/" + name).c_str(), F_OK) == 0; }

    int mount(const std::string& dev) const {
        if (test.empty()) return runPrivilegedOp(privops::kDiskMount, dev);
        if (has("unreadable-" + dev)) return -EFTYPE;
        std::ofstream(test + "/open-" + dev) << "\n";
        return 0;
    }
    int unmount(const std::string& dev) const {
        if (test.empty()) return runPrivilegedOp(privops::kDiskUnmount, dev);
        if (has("busy")) return -EBUSY;
        ::unlink((test + "/open-" + dev).c_str());
        return 0;
    }
    // Unmounted and switched off, where it can be.
    int eject(const std::vector<Stick>& on, size_t usb_disks) const {
        const std::string disk = on.front().is.disk;
        if (test.empty() && !on.front().is.card) {
            std::string ident;
            for (const auto& d : geom::parseDisks(spawnArgvCapture({"geom", "disk", "list", disk}))) if (d.name == disk) ident = d.ident;
            const std::string device = sticks::deviceOf(devices(), ident, usb_disks);
            if (!device.empty()) return runPrivilegedOp(privops::kUsbEject, device);
        }
        for (const auto& s : on)
            if (!s.path.empty())
                if (const int rc = unmount(s.is.dev); rc != 0 && rc != -ENOENT) return rc;
        return 0;
    }
};

const char* words(int rc, bool eject) {
    switch (rc) {
    case 0:       return "";
    case -EPERM:  return "The system uses that disk, so it can't be changed from here.";
    case -EBUSY:  return eject ? "Something on it is still in use. Close it, then press Eject again. Don't pull it out yet."
                               : "It's in use by something else.";
    case -EAGAIN: return "The system is busy with something else. Try again in a moment.";
    case -ENODEV: return "It isn't there any more.";
    case -EFTYPE: return "FreeBSD-X can't read what is on it. Nothing on it was changed.";
    case -EINVAL: return "Restart the computer first, to finish the last update.";   // an older xsessiond
    case kBrokerUnreachable: return kNoRootHelper;
    default: return eject ? "It couldn't be ejected. Don't pull it out yet." : "It couldn't be opened.";
    }
}

shared::StickInfo infoOf(const Stick& s) {
    using shared::personal::put;
    shared::StickInfo i{};
    put(i.dev_, s.is.dev);
    put(i.name_, sticks::nameOf(s.is));
    put(i.path_, s.path);
    i.bytes_ = s.is.bytes;
    struct statfs fs{};
    if (!s.path.empty() && ::statfs(s.path.c_str(), &fs) == 0 && fs.f_bavail > 0) i.free_ = static_cast<uint64_t>(fs.f_bavail) * fs.f_bsize;
    i.card_ = s.is.card ? 1 : 0;
    i.unreadable_ = s.unreadable ? 1 : 0;
    return i;
}

template <typename T>
shared::XBusMessage message(StickOpcode op, const T& payload, uint32_t transaction = 0) {
    static_assert(sizeof(T) <= sizeof(shared::XBusMessage{}.payload_));
    shared::XBusMessage m{};
    m.transaction_id_ = transaction;
    m.opcode_ = static_cast<uint32_t>(op);
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    std::memcpy(m.payload_, &payload, sizeof(payload));
    return m;
}

class Sticks {
public:
    Source from;

    void watch() {
        {   // Those there already are in Files; nobody plugged them in just now.
            std::lock_guard lock(mutex_);
            (void)look();
        }
        const bool test = !from.test.empty();
        UniqueFd devd;
        while (true) {
            if (!test && !devd.isValid()) devd = listen();
            pollfd p{devd.get(), POLLIN, 0};
            // Without devd (or in a test) it looks now and then; with news that waits for the
            // screen to be unlocked, too.
            const int wait = test ? 300 : !devd.isValid() ? 3000 : waiting() ? 1000 : -1;
            const int n = ::poll(&p, devd.isValid() ? 1 : 0, wait);
            if (n > 0) {
                bool news = false;
                if (!drain(devd, news)) devd = {};
                if (!news) continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(700));   // its partitions come a little later
                if (devd.isValid() && !drain(devd, news)) devd = {};
            }
            seen();
        }
    }

    std::vector<Stick> all() {
        std::lock_guard lock(mutex_);
        (void)look();
        return now_;
    }

    shared::StickReply open(const std::string& dev) {
        shared::StickReply r{};
        if (LockService::isLocked()) return say(r, "The screen is locked.");
        std::lock_guard one(acting_);
        const auto there = find(dev);
        if (!there) return say(r, words(-ENODEV, false));
        if (there->path.empty()) {
            const int rc = from.mount(dev);
            LOG_INFO("Sticks: open {}: {}", dev, rc);
            if (rc == -EFTYPE) { std::lock_guard lock(mutex_); unreadable_.insert(dev); }
            if (rc != 0) { changed(); return say(r, words(rc, false)); }
        }
        changed();
        const auto now = find(dev);
        if (!now || now->path.empty()) return say(r, words(-EIO, false));
        { std::lock_guard lock(mutex_); let_go_.erase(now->is.disk); }   // (a card ejected, then opened again)
        r.ok_ = 1;
        shared::personal::put(r.path_, now->path);
        return r;
    }

    shared::StickReply eject(const std::string& dev) {
        shared::StickReply r{};
        std::lock_guard one(acting_);
        const auto there = find(dev);
        if (!there) return say(r, words(-ENODEV, true));
        std::vector<Stick> on;
        size_t usb = 0;
        {
            std::lock_guard lock(mutex_);
            std::set<std::string> disks;
            for (const auto& s : now_) {
                if (s.is.disk == there->is.disk) on.push_back(s);
                if (!s.is.card) disks.insert(s.is.disk);
            }
            usb = disks.size();
            let_go_.insert(there->is.disk);                        // (it goes while this is still under way)
        }
        const int rc = from.eject(on, usb);
        LOG_INFO("Sticks: eject {}: {}", there->is.disk, rc);
        if (rc != 0) { std::lock_guard lock(mutex_); let_go_.erase(there->is.disk); }
        changed();
        if (rc != 0) return say(r, words(rc, true));
        r.ok_ = 1;
        return say(r, sticks::nameOf(there->is) + " can be taken out now.");
    }

private:
    static shared::StickReply say(shared::StickReply r, const std::string& text) { shared::personal::put(r.text_, text); return r; }

    static UniqueFd listen() {
        UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, "/var/run/devd.seqpacket.pipe", sizeof(a.sun_path) - 1);
        if (!fd.isValid() || ::connect(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) return {};
        return fd;
    }
    // All it has to say; `news`: about a disk that may be one of these. False: it's gone.
    static bool drain(const UniqueFd& fd, bool& news) {
        char b[8192];
        while (true) {
            const ssize_t n = ::recv(fd.get(), b, sizeof(b), 0);
            if (n == 0) return false;
            if (n < 0) return errno == EAGAIN || errno == EINTR;
            const std::string_view s(b, static_cast<size_t>(n));
            news = news || s.find("cdev=da") != s.npos || s.find("cdev=mmcsd") != s.npos;
        }
    }

    bool waiting() { std::lock_guard lock(mutex_); return !to_tell_.empty(); }

    std::optional<Stick> find(const std::string& dev) {
        std::lock_guard lock(mutex_);
        (void)look();
        for (const auto& s : now_) if (s.is.dev == dev) return s;
        return std::nullopt;
    }

    // What there is now. (With mutex_ held.) True: something's different.
    bool look() {
        const auto mounted = from.mounted();
        std::vector<Stick> now;
        std::set<std::string> disks, before;
        for (auto& v : from.volumes()) {
            Stick s{std::move(v), {}, false};
            for (const auto& n : s.is.names) if (const auto it = mounted.find(n); it != mounted.end()) s.path = it->second;
            // (Part of the system, mounted by its own rules: none of ours.)
            if (!s.path.empty() && from.test.empty() && !usbeject::mayUnmount(s.path, 1, 2)) continue;
            s.unreadable = s.path.empty() && unreadable_.contains(s.is.dev);
            disks.insert(s.is.disk);
            now.push_back(std::move(s));
        }
        for (const auto& s : now_) before.insert(s.is.disk);
        for (const auto& d : before) {
            if (disks.contains(d)) continue;
            for (const auto& s : now_)
                if (s.is.disk == d && !s.path.empty() && !let_go_.contains(d)) { lost_.push_back(s); break; }
            let_go_.erase(d);
            to_tell_.erase(d);
            std::erase_if(unreadable_, [&](const std::string& dev) { return dev == d || (dev.starts_with(d) && !std::isdigit(static_cast<unsigned char>(dev[d.size()]))); });
        }
        if (looked_) for (const auto& d : disks) if (!before.contains(d)) to_tell_.insert(d);
        looked_ = true;
        const bool different = !std::equal(now.begin(), now.end(), now_.begin(), now_.end(), [](const Stick& a, const Stick& b) {
            return a.is == b.is && a.path == b.path && a.unreadable == b.unreadable;
        });
        now_ = std::move(now);
        if (!from.test.empty()) {                                  // Files may look into a test's, as into /media
            std::vector<fileops::Drive> open;
            for (const auto& s : now_) if (!s.path.empty()) open.push_back({s.is.dev, s.path, true});
            fileops::setTestDrives(std::move(open));
        }
        return different;
    }

    void changed() {
        bool different = false;
        { std::lock_guard lock(mutex_); different = look(); }
        (void)different;                                           // (opening was asked for: told anyway)
        BroadcastXBusMessage(message(StickOpcode::Changed, 0u));
    }

    // A look round, and what the user is told about it.
    void seen() {
        std::vector<Stick> lost, all;
        std::set<std::string> came;
        bool different = false;
        {
            std::lock_guard lock(mutex_);
            different = look();
            lost = std::exchange(lost_, {});
            if (!LockService::isLocked()) came = std::exchange(to_tell_, {});
            all = now_;
        }
        if (different) BroadcastXBusMessage(message(StickOpcode::Changed, 0u));
        for (const auto& s : lost) tell(shared::StickEventKind::Lost, s, 1);
        const bool at_once = !came.empty() && ConfigService::get("sticks.open") == "1";
        for (const auto& d : came) {
            const Stick* biggest = nullptr;
            uint32_t count = 0;
            for (const auto& s : all) if (s.is.disk == d) { ++count; if (!biggest || s.is.bytes > biggest->is.bytes) biggest = &s; }
            if (!biggest) continue;
            if (!at_once || !biggest->path.empty()) { tell(biggest->path.empty() ? shared::StickEventKind::Came : shared::StickEventKind::Opened, *biggest, count); continue; }
            bool fine = true;
            for (const auto& s : all) if (s.is.disk == d) { const bool ok = open(s.is.dev).ok_; if (&s == biggest) fine = ok; }
            const auto now = find(biggest->is.dev);
            if (now) tell(fine ? shared::StickEventKind::Opened : shared::StickEventKind::Failed, *now, count);
        }
    }
    static void tell(shared::StickEventKind kind, const Stick& s, uint32_t count) {
        shared::StickEvent e{};
        e.kind_ = kind;
        e.volumes_ = count;
        e.stick_ = infoOf(s);
        (void)SendToShell(message(StickOpcode::Event, e));
    }

    std::mutex mutex_, acting_;            // acting_: one opened or ejected at a time
    std::vector<Stick> now_, lost_;
    std::set<std::string> to_tell_, let_go_, unreadable_;
    bool looked_ = false;
};

Sticks* g_sticks = nullptr;                // (its thread runs until the end)

}  // namespace

void SticksService::init() noexcept try {
    Source from;
    if (HeadlessService::isHeadless()) {
        const char* dir = std::getenv("FBX_TEST_STICKS");
        if (!dir || !*dir) return;
        from.test = dir;
    }
    g_sticks = new Sticks;
    g_sticks->from = std::move(from);
    std::thread([] { g_sticks->watch(); }).detach();
} catch (...) {}

void SticksService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept try {
    const auto op = static_cast<StickOpcode>(msg.opcode_);
    if (op != StickOpcode::List && op != StickOpcode::Open && op != StickOpcode::Eject) return;
    std::thread([msg, client, op] {        // (a slow stick holds up nobody)
        const auto answer = [&](const auto& payload) {
            const auto m = message(op, payload, msg.transaction_id_);
            (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        };
        if (op == StickOpcode::List) {
            shared::StickPage p{};
            std::memcpy(&p.index_, msg.payload_, sizeof(p.index_));
            const auto all = g_sticks ? g_sticks->all() : std::vector<Stick>{};
            p.count_ = static_cast<uint32_t>(all.size());
            if (p.index_ < all.size()) p.stick_ = infoOf(all[p.index_]);
            return answer(p);
        }
        shared::StickName n{};
        std::memcpy(&n, msg.payload_, sizeof(n));
        const std::string dev(n.dev_, ::strnlen(n.dev_, sizeof(n.dev_)));
        if (g_sticks) return answer(op == StickOpcode::Open ? g_sticks->open(dev) : g_sticks->eject(dev));
        answer(shared::StickReply{});
    }).detach();
} catch (...) {}

}  // namespace fbx::xserver
