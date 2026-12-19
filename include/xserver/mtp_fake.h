#pragma once

// A made-up phone, for tests: a folder on disk, served over PTP/MTP as a device would,
// container by container, in USB packets (short ones and zero-length ones as a device
// sends them). Each folder at its top is a storage ("Internal shared storage").
//
//   locked:   no storages, as an Android phone that's locked (or not set to File transfer)
//   no_zlp:   it doesn't send zero-length packets (some don't)

#include "xserver/mtp_session.h"

#include <algorithm>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace fbx::xserver::mtp {

class FakeDevice : public Link {
public:
    explicit FakeDevice(std::string root, size_t packet = 512) : root_(std::move(root)), packet_(packet) {}
    bool locked = false, no_zlp = false;
    std::string model = "Made-up Phone";
    uint32_t commands = 0;                                       // how many it was sent

    [[nodiscard]] size_t packet() const override { return packet_; }

    int write(const uint8_t* p, size_t n) override {
        if (n == 0) return 0;                                    // (a zero-length packet ends a data phase)
        in_.insert(in_.end(), p, p + n);
        while (in_.size() >= ptp::kHeader) {
            ptp::Reader r(in_.data(), in_.size());
            const uint32_t length = r.u32();
            if (length < ptp::kHeader || length > (256u << 20)) return -EIO;
            if (in_.size() < length) break;
            std::vector<uint8_t> one(in_.begin(), in_.begin() + length);
            in_.erase(in_.begin(), in_.begin() + length);
            take(one);
        }
        return 0;
    }

    int read(uint8_t* p, size_t n, int) override {
        if (out_.empty()) return -ETIMEDOUT;
        auto& front = out_.front();
        const size_t k = std::min(n, front.bytes.size() - front.at);
        std::memcpy(p, front.bytes.data() + front.at, k);
        front.at += k;
        if (front.at == front.bytes.size()) {
            // Ended on a whole packet that filled the read: its zero-length packet is still to come.
            const bool zlp = !no_zlp && !front.bytes.empty() && front.bytes.size() % packet_ == 0 && k == n;
            out_.pop_front();
            if (zlp) out_.push_front({{}, 0});
        }
        return static_cast<int>(k);
    }

private:
    struct Transfer { std::vector<uint8_t> bytes; size_t at = 0; };
    struct Object { std::string path; uint32_t storage = 0, parent = 0; };

    void send(std::vector<uint8_t> b) { out_.push_back({std::move(b), 0}); }
    void respond(uint16_t rc, uint32_t t, const std::vector<uint32_t>& params = {}) { send(ptp::container(ptp::Type::Response, rc, t, params)); }
    void data(uint16_t op, uint32_t t, const std::vector<uint8_t>& body) {
        auto b = ptp::dataHeader(op, t, body.size());
        b.insert(b.end(), body.begin(), body.end());
        send(std::move(b));
    }

    void take(const std::vector<uint8_t>& c) {
        ptp::Container h;
        if (!ptp::parse(c.data(), c.size(), h) && !(c.size() >= ptp::kHeader && c[4] == 2)) return;
        if (c[4] == 2) {                                         // a data phase: for the command before it
            ptp::Reader r(c.data(), c.size());
            (void)r.u32(); (void)r.u16();
            const uint16_t op = r.u16();
            const uint32_t t = r.u32();
            if (!waiting_ || op != waiting_op_ || t != waiting_t_) return;
            waiting_ = false;
            received(op, t, std::vector<uint8_t>(c.begin() + ptp::kHeader, c.end()));
            return;
        }
        if (h.type != ptp::Type::Command) return;
        ++commands;
        command(h.code, h.transaction, h.params);
    }

    [[nodiscard]] std::vector<std::string> storageFolders() const {
        std::vector<std::string> out;
        if (DIR* d = ::opendir(root_.c_str())) {
            while (const dirent* e = ::readdir(d))
                if (e->d_name[0] != '.' && e->d_type == DT_DIR) out.emplace_back(e->d_name);
            ::closedir(d);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    [[nodiscard]] std::string storagePath(uint32_t id) const {
        const auto all = storageFolders();
        const uint32_t i = (id >> 16) - 1;
        if ((id & 0xFFFF) != 1 || i >= all.size()) return {};
        return root_ + "/" + all[i];
    }
    uint32_t handleOf(const std::string& path, uint32_t storage, uint32_t parent) {
        for (const auto& [h, o] : objects_) if (o.path == path) return h;
        objects_[next_] = {path, storage, parent};
        return next_++;
    }
    static bool goodName(const std::string& n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos; }

    void command(uint16_t op, uint32_t t, const std::vector<uint32_t>& a) {
        auto arg = [&](size_t i) { return i < a.size() ? a[i] : 0u; };
        if (op == ptp::GetDeviceInfo) {
            ptp::Writer w;
            w.u16(100).u32(6).u16(100).string("microsoft.com: 1.0;").u16(0);
            w.u32(10);
            for (uint16_t o : {ptp::GetDeviceInfo, ptp::OpenSession, ptp::CloseSession, ptp::GetStorageIDs, ptp::GetStorageInfo,
                               ptp::GetObjectHandles, ptp::GetObjectInfo, ptp::GetObject, ptp::DeleteObject, ptp::SendObjectInfo})
                w.u16(o);
            w.u32(0).u32(0).u32(0).u32(0);
            w.string("Made-up").string(model).string("1.0").string("0001");
            data(op, t, w.b);
            return respond(ptp::Ok, t);
        }
        if (op == ptp::OpenSession) {
            if (open_) return respond(ptp::SessionAlreadyOpen, t);
            open_ = true;
            return respond(ptp::Ok, t);
        }
        if (!open_) return respond(ptp::SessionNotOpen, t);
        switch (op) {
        case ptp::CloseSession: open_ = false; return respond(ptp::Ok, t);
        case ptp::GetStorageIDs: {
            ptp::Writer w;
            const auto all = locked ? std::vector<std::string>{} : storageFolders();
            w.u32(static_cast<uint32_t>(all.size()));
            for (uint32_t i = 0; i < all.size(); ++i) w.u32(((i + 1) << 16) | 1);
            data(op, t, w.b);
            return respond(ptp::Ok, t);
        }
        case ptp::GetStorageInfo: {
            const std::string at = locked ? "" : storagePath(arg(0));
            if (at.empty()) return respond(ptp::InvalidStorageId, t);
            struct statvfs fs{};
            (void)::statvfs(at.c_str(), &fs);
            ptp::Writer w;
            w.u16(3).u16(2).u16(0).u64(uint64_t{fs.f_blocks} * fs.f_frsize).u64(uint64_t{fs.f_bavail} * fs.f_frsize).u32(0xFFFFFFFF);
            w.string(at.substr(at.rfind('/') + 1)).string("");
            data(op, t, w.b);
            return respond(ptp::Ok, t);
        }
        case ptp::GetObjectHandles: {
            const uint32_t storage = arg(0), parent = arg(2) == ptp::kRoot ? 0 : arg(2);
            std::string at = storagePath(storage);
            if (at.empty()) return respond(ptp::InvalidStorageId, t);
            if (parent) {
                const auto it = objects_.find(parent);
                if (it == objects_.end()) return respond(ptp::InvalidParentObject, t);
                at = it->second.path;
            }
            std::vector<std::string> names;
            if (DIR* d = ::opendir(at.c_str())) {
                while (const dirent* e = ::readdir(d)) if (e->d_name[0] != '.') names.emplace_back(e->d_name);
                ::closedir(d);
            }
            std::sort(names.begin(), names.end());
            ptp::Writer w;
            w.u32(static_cast<uint32_t>(names.size()));
            for (const auto& n : names) w.u32(handleOf(at + "/" + n, storage, parent));
            data(op, t, w.b);
            return respond(ptp::Ok, t);
        }
        case ptp::GetObjectInfo: {
            const auto it = objects_.find(arg(0));
            struct stat st{};
            if (it == objects_.end() || ::stat(it->second.path.c_str(), &st) != 0) return respond(ptp::InvalidObjectHandle, t);
            const bool folder = S_ISDIR(st.st_mode);
            ptp::Writer w;
            w.u32(it->second.storage).u16(folder ? ptp::kFormatAssociation : ptp::kFormatUndefined).u16(0);
            w.u32(folder ? 0 : static_cast<uint32_t>(std::min<off_t>(st.st_size, 0xFFFFFFFF)));
            w.u16(0).u32(0).u32(0).u32(0).u32(0).u32(0).u32(0);
            w.u32(it->second.parent).u16(folder ? 1 : 0).u32(0).u32(0);
            char when[32];
            std::tm tm{};
            ::localtime_r(&st.st_mtime, &tm);
            std::strftime(when, sizeof(when), "%Y%m%dT%H%M%S", &tm);
            w.string(it->second.path.substr(it->second.path.rfind('/') + 1)).string(when).string(when).string("");
            data(op, t, w.b);
            return respond(ptp::Ok, t);
        }
        case ptp::GetObject: {
            const auto it = objects_.find(arg(0));
            const int fd = it == objects_.end() ? -1 : ::open(it->second.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) return respond(ptp::InvalidObjectHandle, t);
            std::vector<uint8_t> body;
            uint8_t chunk[65536];
            for (ssize_t n; (n = ::read(fd, chunk, sizeof(chunk))) > 0;) body.insert(body.end(), chunk, chunk + n);
            ::close(fd);
            data(op, t, body);
            return respond(ptp::Ok, t);
        }
        case ptp::DeleteObject: {
            const auto it = objects_.find(arg(0));
            if (it == objects_.end()) return respond(ptp::InvalidObjectHandle, t);
            const std::string path = it->second.path;
            if (removeAll(path) != 0) return respond(ptp::AccessDenied, t);
            std::erase_if(objects_, [&](const auto& o) { return o.second.path == path || o.second.path.starts_with(path + "/"); });
            return respond(ptp::Ok, t);
        }
        case ptp::SendObjectInfo:
        case ptp::SendObject:
            waiting_ = true;
            waiting_op_ = op;
            waiting_t_ = t;
            waiting_args_ = a;
            return;
        default: return respond(ptp::NotSupported, t);
        }
    }

    void received(uint16_t op, uint32_t t, const std::vector<uint8_t>& body) {
        if (op == ptp::SendObject) {
            if (!pending_) return respond(ptp::GeneralError, t);
            const auto it = objects_.find(pending_);
            pending_ = 0;
            if (it == objects_.end()) return respond(ptp::GeneralError, t);
            const int fd = ::open(it->second.path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) return respond(ptp::AccessDenied, t);
            const bool ok = ::write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size());
            ::close(fd);
            return respond(ok ? ptp::Ok : ptp::StoreFull, t);
        }
        ptp::ObjectInfo info;
        if (!ptp::parseObjectInfo(body, info) || !goodName(info.name)) return respond(ptp::GeneralError, t);
        const uint32_t storage = waiting_args_.empty() ? 0 : waiting_args_[0];
        const uint32_t parent = waiting_args_.size() < 2 || waiting_args_[1] == ptp::kRoot ? 0 : waiting_args_[1];
        std::string at = storagePath(storage);
        if (at.empty()) return respond(ptp::InvalidStorageId, t);
        if (parent) {
            const auto it = objects_.find(parent);
            if (it == objects_.end()) return respond(ptp::InvalidParentObject, t);
            at = it->second.path;
        }
        const std::string path = at + "/" + info.name;
        const int made = info.folder() ? ::mkdir(path.c_str(), 0755) : ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (made < 0) return respond(ptp::AccessDenied, t);
        if (!info.folder()) ::close(made);
        const uint32_t h = handleOf(path, storage, parent);
        if (!info.folder()) pending_ = h;
        respond(ptp::Ok, t, {storage, parent ? parent : ptp::kRoot, h});
    }

    static int removeAll(const std::string& path) {
        struct stat st{};
        if (::lstat(path.c_str(), &st) != 0) return -1;
        if (S_ISDIR(st.st_mode)) {
            if (DIR* d = ::opendir(path.c_str())) {
                while (const dirent* e = ::readdir(d))
                    if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) (void)removeAll(path + "/" + e->d_name);
                ::closedir(d);
            }
            return ::rmdir(path.c_str());
        }
        return ::unlink(path.c_str());
    }

    std::string root_;
    size_t packet_;
    std::vector<uint8_t> in_;
    std::deque<Transfer> out_;
    std::map<uint32_t, Object> objects_;
    uint32_t next_ = 0x100, pending_ = 0;
    bool open_ = false, waiting_ = false;
    uint16_t waiting_op_ = 0;
    uint32_t waiting_t_ = 0;
    std::vector<uint32_t> waiting_args_;
};

}  // namespace fbx::xserver::mtp
