// disk_service.cc — com.freebsdx.Disk
//
// Wraps FreeBSD geom/gpart/zpool/mount CLI tools to enumerate disks,
// list partitions, mount/unmount/format/eject, and query ZFS pool status.
// All popen() arguments are validated to prevent shell injection.

#include "xserver/aside.h"
#include "xserver/disk_service.h"
#include "xserver/shell_util.h"
#include "xserver/usb_service.h"
#include "xserver/disk_ops.h"
#include "xserver/stick_list.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/async_shell.h"
#include "xserver/headless_service.h"
#include "shared/personal_data.h"

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }
using fbx::xserver::BroadcastXBusMessage;

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/sysctl.h>

namespace fbx {

using namespace shared;

std::mutex DiskService::mutex_;

// ── Input validation ──────────────────────────────────────────────────────────

bool DiskService::isValidDevice(const std::string& dev) noexcept {
    // Accepts: "ada0", "da1", "nvd0p2", "mmcsd0s1" etc.
    if (dev.empty() || dev.size() > 32) return false;
    if (!std::isalpha(static_cast<unsigned char>(dev[0]))) return false;
    for (char c : dev)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.')
            return false;
    return true;
}

static std::string wire(const char* s, size_t max) { return std::string(s, strnlen(s, max)); }

// ── Size helpers ──────────────────────────────────────────────────────────────

// Parse "(200M)" / "(1.0G)" / "(32G)" → bytes
static uint64_t parseHumanSize(const std::string& s) noexcept {
    if (s.size() < 3) return 0;
    std::string inner = (s[0] == '(') ? s.substr(1, s.size() - 2) : s;
    if (inner.empty()) return 0;
    char unit = inner.back();
    double val = 0.0;
    try { val = std::stod(inner.substr(0, inner.size() - 1)); }
    catch (...) { return 0; }
    switch (unit) {
        case 'K': return static_cast<uint64_t>(val * 1024.0);
        case 'M': return static_cast<uint64_t>(val * 1024.0 * 1024.0);
        case 'G': return static_cast<uint64_t>(val * 1024.0 * 1024.0 * 1024.0);
        case 'T': return static_cast<uint64_t>(val * 1024.0 * 1024.0 * 1024.0 * 1024.0);
        default:  return static_cast<uint64_t>(val);
    }
}

// ── Disk enumeration ──────────────────────────────────────────────────────────

std::vector<DiskInfo> DiskService::enumerateDisks() noexcept {
    std::vector<DiskInfo> disks;

    // Bounded so a wedged GEOM tasting can't hang the event loop forever.
    std::string output = xserver::runCapped({"geom", "disk", "list"});

    DiskInfo cur{};
    bool in_disk = false;

    std::istringstream ss(output);
    std::string line;
    while (std::getline(ss, line)) {
        auto trim = [](std::string s) {
            while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
            while (!s.empty() && std::isspace((unsigned char)s.back()))  s.pop_back();
            return s;
        };

        if (line.rfind("Geom name:", 0) == 0) {
            if (in_disk) disks.push_back(cur);
            cur = {};
            auto name = trim(line.substr(10));
            std::strncpy(cur.name_, name.c_str(), sizeof(cur.name_) - 1);
            in_disk = true;
        } else if (in_disk) {
            auto pos = line.find(':');
            if (pos == std::string::npos) continue;
            auto key = trim(line.substr(0, pos));
            auto val = trim(line.substr(pos + 1));

            if (key == "Mediasize") {
                // "500107862016 (465G)"
                try { cur.size_bytes_ = std::stoull(val); } catch (...) {}
            } else if (key == "descr") {
                std::strncpy(cur.model_, val.c_str(), sizeof(cur.model_) - 1);
            } else if (key == "ident") {
                std::strncpy(cur.serial_, val.c_str(), sizeof(cur.serial_) - 1);
            } else if (key == "rotationrate") {
                // 0 = SSD, unknown = removable/unknown, >0 = HDD
                cur.is_removable_ = (val == "unknown") ? 1 : 0;
            }
        }
    }
    if (in_disk) disks.push_back(cur);
    return disks;
}

static std::string geomList() {
    size_t len = 0;
    if (::sysctlbyname("kern.geom.conftxt", nullptr, &len, nullptr, 0) != 0) return {};
    std::string conf(len + 4096, '\0');
    len = conf.size();
    if (::sysctlbyname("kern.geom.conftxt", conf.data(), &len, nullptr, 0) != 0) return {};
    conf.resize(::strnlen(conf.data(), len));
    return conf;
}
// What the file system on a partition is called: GEOM knows most, and an XTFS volume's is
// where root left it (disk.name).
static std::string nameOn(const std::string& dev) {
    const std::string conf = geomList();
    std::string name = xserver::sticks::nameOn(conf, dev);
    if (name.empty()) {
        std::ifstream f(std::string(xserver::diskops::kNamesFolder) + "/" + dev);
        std::getline(f, name);
        name = xserver::diskops::volumeName(name);
    }
    return name;
}

// What it's formatted as, where root left that (disk.name); "" where nobody looked.
static std::string typeOn(const std::string& dev) {
    const char* test = xserver::HeadlessService::isHeadless() ? std::getenv("FBX_TEST_STICKS") : nullptr;   // (sticks_service.cc)
    std::ifstream f(test && *test ? std::string(test) + "/type-" + dev
                                  : std::string(xserver::diskops::kNamesFolder) + "/" + dev + xserver::diskops::kTypeEnding);
    std::string type;
    std::getline(f, type);
    return xserver::diskops::typeKey(type);
}

// The room taken on it, and its name.
static void describe(PartitionInfo& pi) {
    std::string name = nameOn(pi.name_);
    if (name.size() >= sizeof(pi.label_)) {                        // (cut between letters)
        size_t n = sizeof(pi.label_) - 1;
        while (n > 0 && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
        name.resize(n);
    }
    std::memcpy(pi.label_, name.data(), name.size());
    struct statfs fs{};
    // (Only while it's mounted, and only if that's what is mounted there.)
    if (!pi.is_mounted_ || ::statfs(pi.mount_point_, &fs) != 0) return;
    const std::string_view from = fs.f_mntfromname;
    if (!from.starts_with("/dev/") || xserver::sticks::deviceOfLabel(geomList(), from.substr(5)) != pi.name_) return;
    pi.used_bytes_ = (fs.f_blocks - std::min(fs.f_bfree, fs.f_blocks)) * fs.f_bsize;
    pi.used_known_ = 1;
}

// ── Partition enumeration ─────────────────────────────────────────────────────

std::vector<PartitionInfo> DiskService::listPartitions(const std::string& disk) noexcept {
    std::vector<PartitionInfo> parts;

    const std::string conf = geomList();
    // Get mount info: device → mountpoint
    std::map<std::string, std::string> mounts, kinds;
    {
        std::istringstream mss(xserver::runCapped({"mount"}));
        std::string mline;
        while (std::getline(mss, mline)) {
            // "/dev/ada0p3 on / (ufs, local, ...)"
            auto on_pos = mline.find(" on ");
            if (on_pos == std::string::npos) continue;
            std::string dev = mline.substr(0, on_pos);
            // (By its label, often: /dev/gpt/efiboot0 is what's mounted, and the partition said it wasn't.)
            if (dev.rfind("/dev/", 0) == 0) dev = xserver::sticks::deviceOfLabel(conf, std::string_view(dev).substr(5));
            auto paren = mline.find(" (", on_pos + 4);
            if (paren == std::string::npos) continue;
            std::string mnt = mline.substr(on_pos + 4, paren - on_pos - 4);
            mounts[dev] = mnt;
            kinds[dev] = mline.substr(paren + 2, mline.find_first_of(",)", paren + 2) - paren - 2);
        }
    }

    // gpart show -p: full provider names (bounded so it can't hang the loop)
    std::istringstream gss(xserver::runCapped({"gpart", "show", "-p", disk}));
    std::string line;
    while (std::getline(gss, line)) {
        // Header: "=>     40  976773088  ada0  GPT  (465G)"
        if (!line.empty() && line[0] == '=') continue;
        // Skip blank lines
        bool all_space = true;
        for (char c : line) if (!std::isspace((unsigned char)c)) { all_space = false; break; }
        if (all_space) continue;

        // Partition: "         40     409600  ada0p1  efi  (200M)"
        std::istringstream iss(line);
        uint64_t start_sec, size_sec;
        std::string name, type;
        if (!(iss >> start_sec >> size_sec >> name >> type)) continue;
        if (name == "-") continue;                                // ("- free -": nothing there yet)

        // Skip the disk itself (no 'p' in name means it's the disk header entry)
        if (name == disk) continue;

        PartitionInfo pi{};
        std::strncpy(pi.disk_, disk.c_str(),  sizeof(pi.disk_) - 1);
        std::strncpy(pi.name_, name.c_str(),  sizeof(pi.name_) - 1);
        std::strncpy(pi.fs_type_, type.c_str(), sizeof(pi.fs_type_) - 1);
        // (Not the "(200M)" at the line's end: it's rounded, and "[active]" may stand before it.)
        pi.size_bytes_ = xserver::sticks::sizeOn(conf, name);
        if (pi.size_bytes_ == 0) pi.size_bytes_ = size_sec * 512;

        // Check mount
        auto it = mounts.find(name);
        if (it != mounts.end()) {
            pi.is_mounted_ = 1;
            std::strncpy(pi.mount_point_, it->second.c_str(),
                         sizeof(pi.mount_point_) - 1);
        }
        // (The table says what it was set aside for; what's on it may be something else.)
        std::string is = typeOn(name);
        if (is.empty() && type != "efi") is = kinds[name];
        if (!is.empty()) shared::personal::put(pi.fs_type_, is);
        describe(pi);
        parts.push_back(pi);
    }
    // No partitions: the disk is used whole, as many sticks are, or there's nothing on it.
    if (parts.empty()) {
        for (const auto& d : enumerateDisks()) {
            if (disk != d.name_ || d.size_bytes_ == 0) continue;
            PartitionInfo pi{};
            std::strncpy(pi.disk_, disk.c_str(), sizeof(pi.disk_) - 1);
            std::strncpy(pi.name_, disk.c_str(), sizeof(pi.name_) - 1);
            pi.size_bytes_ = d.size_bytes_;
            if (const auto it = mounts.find(disk); it != mounts.end()) {
                pi.is_mounted_ = 1;
                std::strncpy(pi.mount_point_, it->second.c_str(), sizeof(pi.mount_point_) - 1);
            }
            const std::string is = typeOn(disk);
            shared::personal::put(pi.fs_type_, is.empty() ? kinds[disk] : is);
            describe(pi);
            parts.push_back(pi);
        }
    }
    return parts;
}

// ── ZFS pool enumeration ──────────────────────────────────────────────────────

std::vector<ZpoolInfo> DiskService::listZpools() noexcept {
    std::vector<ZpoolInfo> pools;

    // Bounded so a wedged/suspended pool can't hang the event loop.
    std::istringstream zss(xserver::runCapped({"zpool", "list", "-H", "-o", "name,size,alloc,free,health"}));
    std::string line;
    while (std::getline(zss, line)) {
        std::istringstream iss(line);
        std::string name, size_s, alloc_s, free_s, health;
        if (!(iss >> name >> size_s >> alloc_s >> free_s >> health)) continue;

        ZpoolInfo pi{};
        std::strncpy(pi.name_,   name.c_str(),   sizeof(pi.name_)   - 1);
        std::strncpy(pi.health_, health.c_str(), sizeof(pi.health_) - 1);
        pi.size_bytes_ = parseHumanSize(size_s);
        pi.used_bytes_ = parseHumanSize(alloc_s);
        pi.free_bytes_ = parseHumanSize(free_s);
        pools.push_back(pi);
    }
    return pools;
}

// ── Response helper ───────────────────────────────────────────────────────────

void DiskService::sendStatus(std::shared_ptr<IpcSocket> client, uint32_t txn,
                             bool ok, const std::string& msg_text) noexcept {
    DiskStatusResponse resp{};
    resp.success_ = ok ? 1 : 0;
    std::strncpy(resp.message_, msg_text.c_str(), sizeof(resp.message_) - 1);
    XBusMessage out{};
    out.transaction_id_ = txn;
    std::strncpy(out.service_name_, "com.freebsdx.Disk",
                 sizeof(out.service_name_) - 1);
    out.opcode_ = static_cast<uint32_t>(DiskOpcode::DiskChanged);
    std::memcpy(out.payload_, &resp, sizeof(resp));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
}

template <typename Page, typename Item, typename Set>
static void fillPage(Page& page, uint32_t want, const std::vector<Item>& items, Set set) {
    uint32_t total = static_cast<uint32_t>(items.size());
    page.page_  = want;
    page.total_ = total;
    if (want < total) {
        page.has_more_ = (want + 1 < total) ? 1 : 0;
        page.count_    = 1;
        set(items[want]);
    }
}

template <typename Page>
static void sendPage(IpcSocket& client, uint32_t txn, DiskOpcode op, const Page& page) noexcept {
    XBusMessage resp{};
    resp.transaction_id_ = txn;
    std::strncpy(resp.service_name_, "com.freebsdx.Disk", sizeof(resp.service_name_) - 1);
    resp.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(resp.payload_, &page, sizeof(page));
    client.sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
}

static void broadcastDiskChanged() noexcept {
    XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.Disk",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(DiskOpcode::DiskChanged);
    BroadcastXBusMessage(msg);
}

// ── Public API ────────────────────────────────────────────────────────────────

void DiskService::init() noexcept {
    std::cout << "[DiskService] ready\n";
}

void DiskService::handleMessage(const XBusMessage& msg,
                                std::shared_ptr<IpcSocket> client) noexcept {
    auto op = static_cast<DiskOpcode>(msg.opcode_);
    const uint32_t txn = msg.transaction_id_;   // worker threads reply with it after msg is gone

    // The lists are paged: one request, one reply, the page asked for (an empty
    // request is page 0). The client fetches the next while has_more_ is set.
    uint32_t want = 0;
    std::memcpy(&want, msg.payload_, sizeof(want));

    // ── ListDisks ─────────────────────────────────────────────────────────────
    if (op == DiskOpcode::ListDisks) {
        auto disks = enumerateDisks();
        DiskListPage page{};
        fillPage(page, want, disks, [&](const DiskInfo& d) { page.disk_ = d; });
        sendPage(*client, txn, op, page);
        return;
    }

    // ── ListPartitions ────────────────────────────────────────────────────────
    if (op == DiskOpcode::ListPartitions) {
        DiskPartitionsRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string disk(req.disk_, strnlen(req.disk_, sizeof(req.disk_)));
        if (!isValidDevice(disk)) { sendStatus(client, txn, false, "Invalid device name"); return; }

        auto parts = listPartitions(disk);
        PartitionListPage page{};
        fillPage(page, req.page_, parts, [&](const PartitionInfo& p) { page.partition_ = p; });
        sendPage(*client, txn, op, page);
        return;
    }

    // ── ListZpools ────────────────────────────────────────────────────────────
    if (op == DiskOpcode::ListZpools) {
        auto pools = listZpools();
        ZpoolListPage page{};
        fillPage(page, want, pools, [&](const ZpoolInfo& z) { page.pool_ = z; });
        sendPage(*client, txn, op, page);
        return;
    }

    // ── Mount, unmount, format: the root daemon's (what it refuses: disk_ops.h) ──
    if (op == DiskOpcode::Mount || op == DiskOpcode::Unmount || op == DiskOpcode::Format || op == DiskOpcode::FormatDisk) {
        std::string verb, arg, done;
        const bool formats = op == DiskOpcode::Format || op == DiskOpcode::FormatDisk;
        if (formats) {
            DiskFormatRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            std::string fs = wire(req.fs_type_, sizeof(req.fs_type_));
            if (fs == "msdos") fs = "fat32";
            verb = op == DiskOpcode::Format ? xserver::privops::kDiskFormat : xserver::privops::kDiskErase;
            arg = wire(req.device_, sizeof(req.device_)) + ":" + fs + ":" + wire(req.label_, sizeof(req.label_));
            done = "Format complete";
        } else {                                  // (both start with the partition's name)
            arg = wire(reinterpret_cast<const char*>(msg.payload_), sizeof(DiskNameRequest::name_));
            verb = op == DiskOpcode::Mount ? xserver::privops::kDiskMount : xserver::privops::kDiskUnmount;
            done = op == DiskOpcode::Mount ? "Mounted in /media/" + arg : "Unmounted";
        }
        if (!xserver::privops::validateOp(verb, arg)) {
            sendStatus(client, txn, false, formats
                ? "A label can have up to 11 letters, digits, - and _." : "That isn't a partition.");
            return;
        }
        xserver::aside([verb, arg, done, op, formats, client, txn]() {
            try {
                const int rc = xserver::runPrivilegedOp(verb, arg);
                broadcastDiskChanged();
                const char* why = "";
                switch (rc) {
                case 0:       break;
                case -EPERM:  why = "The system uses that disk, so it can't be changed from here."; break;
                case -EBUSY:  why = "Something on it is in use. Close it, or unmount it first, and try again."; break;
                case -EAGAIN: why = "The system is busy with something else. Try again in a moment."; break;
                case -ENODEV: why = "There is no such partition any more."; break;
                case -ENOENT: why = "It isn't mounted."; break;
                case -EROFS: case -EACCES: why = "It can't be written to. A card may have a small switch on its side that locks it."; break;
                case -ENOSPC: why = "It's too small for that."; break;
                case -EOPNOTSUPP: why = "A part of FreeBSD-X that reads XTFS is missing. Install the freebsd-x-kmod package for this version of FreeBSD."; break;
                case -EFTYPE: why = "FreeBSD-X can't read what is on it."; break;
                case -EINVAL: why = "Restart the computer first, to finish the last update."; break;   // an older xsessiond
                case xserver::kBrokerUnreachable: why = "The system service (xsessiond) isn't running."; break;
                default: why = formats ? "It couldn't be formatted." : op == DiskOpcode::Mount
                                                        ? "It couldn't be mounted." : "It couldn't be unmounted."; break;
                }
                DiskService::sendStatus(client, txn, rc == 0, rc == 0 ? done : why);
            } catch (...) {
                DiskService::sendStatus(client, txn, false, "Internal error");
            }
        });
        return;
    }

    // ── Eject ─────────────────────────────────────────────────────────────────
    if (op == DiskOpcode::Eject) {
        const auto* req = reinterpret_cast<const DiskNameRequest*>(msg.payload_);
        std::string dev(req->name_, strnlen(req->name_, sizeof(req->name_)));
        if (!isValidDevice(dev)) { sendStatus(client, txn, false, "Invalid device"); return; }
        xserver::aside([dev, client, txn]() {
            try {
                const std::string why = fbx::xserver::UsbService::ejectDisk(dev);
                broadcastDiskChanged();
                DiskService::sendStatus(client, txn, why.empty(), why.empty() ? "Ejected" : why);
            } catch (...) {
                DiskService::sendStatus(client, txn, false, "Internal error");
            }
        });
        return;
    }
}

} // namespace fbx
