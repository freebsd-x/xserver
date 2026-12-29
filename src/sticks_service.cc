#include "xserver/aside.h"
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
#include "xserver/media_ops.h"
#include "xserver/usb_media.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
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
    Volume      is;                    // (a phone or camera: is.media)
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
        std::vector<Volume> out;
        if (test.empty()) {
            const std::string all = readSysctl("kern.geom.conftxt");
            out = sticks::volumes(all, all.find(" DISK da") != std::string::npos && !devices().empty());
        } else {
            std::ifstream f(test + "/conftxt");
            std::stringstream s;
            s << f.rdbuf();
            out = sticks::volumes(s.str(), true);
        }
        for (auto& v : out) {
            const std::string name = readBy(v);
            if (v.label.empty()) v.label = name;
        }
        for (auto& m : media()) out.push_back(std::move(m));
        {
            std::lock_guard lock(names_mutex_);                     // (taken out: another may come there)
            std::erase_if(asked_, [&](const auto& a) { return std::ranges::none_of(out, [&](const Volume& v) { return v.dev == a.first; }); });
        }
        return out;
    }

    // What only root can read off it (disk.name): what it's formatted as, and the name of one GEOM
    // knows none of, an XTFS volume's. Asked once while it's there; what root found is read each
    // time, as formatting it changes that. (A test's: "type-<dev>" and "name-<dev>" in its folder.)
    [[nodiscard]] std::string readBy(Volume& v) const {
        if (test.empty()) {
            std::lock_guard lock(names_mutex_);
            const auto it = asked_.find(v.dev);
            if (it == asked_.end() || it->second != v.bytes) {
                const int rc = runPrivilegedOp(privops::kDiskName, v.dev);
                if (rc == kBrokerUnreachable || rc == -EAGAIN) return {};   // (asked again the next time)
                asked_[v.dev] = v.bytes;
            }
        }
        const std::string found = std::string(diskops::kNamesFolder) + "/" + v.dev;
        std::ifstream t(test.empty() ? found + diskops::kTypeEnding : test + "/type-" + v.dev);
        std::getline(t, v.type);
        v.type = diskops::typeKey(v.type);
        std::ifstream f(test.empty() ? found : test + "/name-" + v.dev);
        std::string name(64, '\0');
        f.read(name.data(), static_cast<std::streamsize>(name.size()));
        name.resize(static_cast<size_t>(std::max<std::streamsize>(0, f.gcount())));
        return diskops::volumeName(name);
    }

    // Phones and cameras: the USB devices no driver has, each asked about once
    // (media.grant: root reads what it is, and hands a phone or camera to the user).
    // A test's: lines of "<bus.address> phone|camera <name>" in its folder's "media".
    [[nodiscard]] std::vector<Volume> media() const {
        std::vector<Volume> out;
        const auto add = [&](const std::string& address, usbmedia::Kind kind, const std::string& name) {
            Volume v;
            v.dev = v.disk = "usb" + address;
            v.label = name;
            v.media = static_cast<uint32_t>(kind);
            v.address = address;
            if (const std::string at = folderFor(v.address); !at.empty()) v.names = {"mtp:" + at};
            out.push_back(std::move(v));
        };
        if (!test.empty()) {
            std::ifstream f(test + "/media");
            for (std::string line; std::getline(f, line);) {
                std::istringstream w(line);
                std::string address, kind, name;
                w >> address >> kind;
                std::getline(w >> std::ws, name);
                uint32_t bus = 0, addr = 0;
                if (usbmedia::parseAddress(address, bus, addr) && (kind == "phone" || kind == "camera"))
                    add(address, kind == "phone" ? usbmedia::Kind::Phone : usbmedia::Kind::Camera, name);
            }
            return numbered(std::move(out));
        }
        std::vector<std::string> ugens;
        if (DIR* d = ::opendir("/dev")) {
            while (const dirent* e = ::readdir(d)) if (std::string_view(e->d_name).starts_with("ugen")) ugens.emplace_back(e->d_name);
            ::closedir(d);
        }
        // (What was found is added after the lock is let go: add() asks folderFor(), which
        // takes it too, and a second lock on one thread throws, which ended the desktop.)
        std::vector<std::pair<std::string, Known>> found;
        {
        std::lock_guard lock(media_mutex_);
        std::set<std::string> there;
        const auto loose = usbmedia::unclaimed(ugens, ugens.empty() ? std::string{} : spawnArgvCapture({"/usr/sbin/devinfo", "-v"}));
        for (const auto& address : loose) {
            there.insert(address);
            auto it = known_.find(address);
            if (it == known_.end()) {
                Known k;
                const int rc = runPrivilegedOp(privops::kMediaGrant, address);
                k.kind = rc == 2 ? usbmedia::Kind::Phone : rc == 3 ? usbmedia::Kind::Camera : usbmedia::Kind::None;
                if (rc == kBrokerUnreachable) continue;                    // (asked again once it's there)
                if (k.kind != usbmedia::Kind::None)
                    k.name = usbmedia::nameOf(usbmedia::namesOf(spawnArgvCapture({"/usr/sbin/usbconfig", "-d", "ugen" + address, "dump_device_desc"})), k.kind);
                LOG_INFO("Sticks: usb {}: {}", address, k.kind == usbmedia::Kind::None ? "not a phone or camera" : k.name);
                it = known_.emplace(address, std::move(k)).first;
            }
            if (it->second.kind != usbmedia::Kind::None) found.emplace_back(address, it->second);
        }
        std::erase_if(known_, [&](const auto& k) { return !there.contains(k.first); });   // (unplugged: a new one may come there)
        }
        for (const auto& [address, k] : found) add(address, k.kind, k.name);
        return numbered(std::move(out));
    }

    // Two of the same name (two Pixel 8s): "Pixel 8", "Pixel 8 2", in the order they're on USB.
    static std::vector<Volume> numbered(std::vector<Volume> all) {
        std::map<std::string, int> seen;
        for (auto& v : all) if (const int n = ++seen[v.label]; n > 1) v.label += " " + std::to_string(n);
        return all;
    }

    // Where a phone or camera is open: the folder chosen when it was opened; "" if it isn't.
    // (Not one its name would have: another of the same name may be open there.)
    [[nodiscard]] std::string folderFor(const std::string& address) const {
        std::lock_guard lock(media_mutex_);
        const auto it = folders_.find(address);
        return it == folders_.end() ? std::string{} : it->second;
    }
    [[nodiscard]] std::string base() const { return test.empty() ? "/media" : test + "/media.d"; }
    // What's mounted: from (without /dev/) → where.
    [[nodiscard]] std::map<std::string, std::string> mounted() const {
        std::map<std::string, std::string> out;
        if (!test.empty()) {
            for (const auto& v : volumes()) {
                if (!has("open-" + v.dev)) continue;
                if (!v.media) out[v.dev] = test + "/" + v.dev;
            }
            return withMedia(std::move(out));
        }
        int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
        std::vector<struct statfs> all(static_cast<size_t>(std::max(0, n)) + 8);
        n = ::getfsstat(all.data(), static_cast<long>(all.size() * sizeof(struct statfs)), MNT_NOWAIT);
        for (int i = 0; i < n; ++i) {
            const auto& fs = all[static_cast<size_t>(i)];
            const std::string_view from = fs.f_mntfromname;
            if (from.starts_with("/dev/")) out[std::string(from.substr(5))] = fs.f_mntonname;
        }
        return withMedia(std::move(out));
    }
    // And the phones and cameras that are open: known by where (media_ops.h).
    std::map<std::string, std::string> withMedia(std::map<std::string, std::string> out) const {
        std::lock_guard lock(media_mutex_);
        for (const auto& [address, root] : folders_) if (mediaops::owns(root)) out["mtp:" + root] = root;
        return out;
    }
    [[nodiscard]] bool has(const std::string& name) const { return ::access((test + "/" + name).c_str(), F_OK) == 0; }

    int mount(const Volume& v) const {
        if (v.media) return openMedia(v);
        const std::string& dev = v.dev;
        if (test.empty()) return runPrivilegedOp(privops::kDiskMount, dev);
        if (has("unreadable-" + dev)) return -EFTYPE;
        std::ofstream(test + "/open-" + dev) << "\n";
        return 0;
    }
    int unmount(const Volume& v, bool force = false) const {
        if (v.media) return closeMedia(v, force);
        const std::string& dev = v.dev;
        if (test.empty()) return runPrivilegedOp(privops::kDiskUnmount, dev);
        if (has("busy")) return -EBUSY;
        ::unlink((test + "/open-" + dev).c_str());
        return 0;
    }
    // Unmounted and switched off, where it can be.
    int eject(const std::vector<Stick>& on, size_t usb_disks) const {
        const std::string disk = on.front().is.disk;
        if (test.empty() && !on.front().is.card && !on.front().is.media) {
            std::string ident;
            for (const auto& d : geom::parseDisks(spawnArgvCapture({"geom", "disk", "list", disk}))) if (d.name == disk) ident = d.ident;
            const std::string device = sticks::deviceOf(devices(), ident, usb_disks);
            if (!device.empty()) return runPrivilegedOp(privops::kUsbEject, device);
        }
        for (const auto& s : on)
            if (!s.path.empty())
                if (const int rc = unmount(s.is); rc != 0 && rc != -ENOENT) return rc;
        return 0;
    }

    // A phone or camera opened: its xmtp started (media_ops.h), and shown in Files as a folder
    // of its own, /media/<its name>, that isn't on disk. (A test's: a made-up phone, the
    // folder usb<address> in its folder; "locked" in that: it shows nothing.)
    int openMedia(const Volume& v) const {
        uint32_t bus = 0, addr = 0;
        if (!usbmedia::parseAddress(v.address, bus, addr)) return -ENODEV;
        const std::string want = usbmedia::folderOf(sticks::nameOf(v));
        if (!usbmedia::safeFolder(want)) return -EINVAL;
        std::string root;
        for (int i = 1; i <= 9 && root.empty(); ++i) {             // ("Pixel 8", "Pixel 8 2", …: one may be taken)
            const std::string at = base() + "/" + (i == 1 ? want : want + " " + std::to_string(i));
            struct stat st{};
            bool taken = ::lstat(at.c_str(), &st) == 0;            // (a stick's, or anything in /media)
            { std::lock_guard lock(media_mutex_); for (const auto& [a, f] : folders_) taken = taken || f == at; }
            if (!taken) root = at;
        }
        if (root.empty()) return -EEXIST;
        const std::vector<std::string> how = test.empty() ? std::vector<std::string>{"usb", v.address}
                                                          : std::vector<std::string>{"fake", test + "/usb" + v.address};
        if (const int e = mediaops::open(root, how)) {
            LOG_WARN("Sticks: {} didn't open: {}", v.dev, std::strerror(e));
            return e == ENOENT ? kNoProgram : v.media == static_cast<uint32_t>(usbmedia::Kind::Camera) ? kCameraFailed : kMediaFailed;
        }
        { std::lock_guard lock(media_mutex_); folders_[v.address] = root; }
        if (!test.empty()) std::ofstream(test + "/open-" + v.dev) << "\n";
        return 0;
    }
    int closeMedia(const Volume& v, bool force) const {
        const std::string root = folderFor(v.address);
        if (root.empty()) return -ENOENT;                            // (not open)
        if (!test.empty()) {
            if (has("busy") && !force) return -EBUSY;
            ::unlink((test + "/open-" + v.dev).c_str());
        }
        mediaops::close(root);
        std::lock_guard lock(media_mutex_);
        folders_.erase(v.address);
        return 0;
    }
    static constexpr int kNoProgram = -2001, kMediaFailed = -2003, kCameraFailed = -2004;

private:
    struct Known { usbmedia::Kind kind = usbmedia::Kind::None; std::string name; };
    mutable std::mutex media_mutex_, names_mutex_;
    mutable std::map<std::string, uint64_t> asked_;       // sticks whose name root has looked for, and their size
    mutable std::map<std::string, Known> known_;          // what each USB address was found to be
    mutable std::map<std::string, std::string> folders_;  // where each phone or camera is open
};

const char* words(int rc, bool eject) {
    switch (rc) {
    case 0:       return "";
    case -EPERM:  return "The system uses that disk, so it can't be changed from here.";
    case -EBUSY:  return eject ? "Something on it is still in use. Close it, then press Eject again. Don't pull it out yet."
                               : "It's in use by something else.";
    case -EAGAIN: return "The system is busy with something else. Try again in a moment.";
    case -ENODEV: return "It isn't there any more.";
    case -EOPNOTSUPP: return "A part of FreeBSD-X that reads XTFS is missing. Install the freebsd-x-kmod package for this version of FreeBSD.";
    case -EFTYPE: return "FreeBSD-X can't read what is on it. Nothing on it was changed.";
    case -EINVAL: return "Restart the computer first, to finish the last update.";   // an older xsessiond
    case kBrokerUnreachable: return kNoRootHelper;
    case Source::kNoProgram: return "A part of FreeBSD-X that opens phones and cameras (xmtp) is missing. Reinstall FreeBSD-X.";
    case Source::kMediaFailed: return "Unlock the phone, and on it choose File transfer. Then open it again.";
    case Source::kCameraFailed: return "Turn the camera on (some need to be set to PC or PTP mode). Then open it again.";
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
    i.kind_ = s.is.media ? s.is.media : s.is.card ? 1u : 0u;   // (StickKind)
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
            const int rc = from.mount(there->is);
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
            news = news || s.find("cdev=da") != s.npos || s.find("cdev=mmcsd") != s.npos ||
                   s.find("ugen=ugen") != s.npos || s.find("cdev=ugen") != s.npos;   // (a phone or camera)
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
        for (const auto& s : lost) {
            if (s.is.media) (void)from.unmount(s.is, true);   // (its program has nothing to talk to: let the folder go)
            tell(shared::StickEventKind::Lost, s, 1);
        }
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
    g_sticks->from.test = from.test;
    aside([] { g_sticks->watch(); });
} catch (...) {}

void SticksService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept try {
    const auto op = static_cast<StickOpcode>(msg.opcode_);
    if (op != StickOpcode::List && op != StickOpcode::Open && op != StickOpcode::Eject) return;
    aside([msg, client, op] {        // (a slow stick holds up nobody)
        const auto answer = [&](const auto& payload) {
            const auto m = message(op, payload, msg.transaction_id_);
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        };
        if (op == StickOpcode::List) {
            shared::StickPage p{};
            std::memcpy(&p.index_, msg.payload_, sizeof(p.index_));
            const auto all = g_sticks ? g_sticks->all() : std::vector<Stick>{};
            p.count_ = static_cast<uint32_t>(all.size());
            if (p.index_ < all.size()) {
                p.stick_ = infoOf(all[p.index_]);
                shared::personal::put(p.type_, all[p.index_].is.type);
            }
            return answer(p);
        }
        shared::StickName n{};
        std::memcpy(&n, msg.payload_, sizeof(n));
        const std::string dev(n.dev_, ::strnlen(n.dev_, sizeof(n.dev_)));
        if (g_sticks) return answer(op == StickOpcode::Open ? g_sticks->open(dev) : g_sticks->eject(dev));
        answer(shared::StickReply{});
    });
} catch (...) {}

}  // namespace fbx::xserver
