#pragma once

// A PTP/MTP session with a phone or camera over its two bulk pipes: our own (MIT), from the
// published PTP-over-USB and MTP specifications. The pipes are a Link: libusb in xmtp, a
// made-up device (mtp_fake.h) in tests. Everything the device says is checked (ptp.h); an
// answer that doesn't fit is an error.
//
// Each call returns 0, a PTP response code that isn't OK (0x2002…), or -errno for the pipe.

#include "xserver/ptp.h"

#include <cerrno>
#include <functional>

namespace fbx::xserver::mtp {

// The two bulk pipes. A read is one USB transfer: it ends when `n` bytes have come or the
// device sends a short packet (a zero-length one, after a whole number of packets).
class Link {
public:
    virtual ~Link() = default;
    [[nodiscard]] virtual size_t packet() const = 0;                         // the bulk pipes' packet size
    virtual int write(const uint8_t* p, size_t n) = 0;                       // 0 or -errno; n 0: a zero-length packet
    virtual int read(uint8_t* p, size_t n, int timeout_ms) = 0;              // bytes, or -errno (-ETIMEDOUT)
};

class Session {
public:
    static constexpr size_t kBuffer = 256 * 1024;   // a read's: a whole number of packets
    static constexpr int kWait = 15000;             // ms: a phone can be slow to make a listing
    static constexpr size_t kMostListing = 64 << 20;// what a data set (not a file) may be

    explicit Session(Link& link) : link_(link), buf_(kBuffer) {}

    // GetDeviceInfo, then OpenSession (one left open by somebody before is closed first).
    int open() {
        std::vector<uint8_t> d;
        if (const int e = transact(ptp::GetDeviceInfo, {}, &d)) return e;
        if (!ptp::parseDeviceInfo(d, info_)) return ptp::GeneralError;
        transaction_ = 0;
        int e = transact(ptp::OpenSession, {1});
        if (e == ptp::SessionAlreadyOpen) {
            (void)transact(ptp::CloseSession, {});
            transaction_ = 0;
            e = transact(ptp::OpenSession, {1});
        }
        if (e == 0) open_ = true;
        return e;
    }
    int close() {
        if (!open_) return 0;
        open_ = false;
        return transact(ptp::CloseSession, {});
    }
    [[nodiscard]] const ptp::DeviceInfo& device() const { return info_; }

    int storages(std::vector<uint32_t>& out) {
        std::vector<uint8_t> d;
        if (const int e = transact(ptp::GetStorageIDs, {}, &d)) return e;
        ptp::Reader r(d);
        out = r.array<uint32_t>();
        std::erase_if(out, [](uint32_t id) { return (id & 0xFFFF) == 0; });   // (a slot with nothing in it: an empty card reader)
        return r.ok() ? 0 : ptp::GeneralError;
    }
    int storage(uint32_t id, ptp::StorageInfo& out) {
        std::vector<uint8_t> d;
        if (const int e = transact(ptp::GetStorageInfo, {id}, &d)) return e;
        return ptp::parseStorageInfo(d, out) ? 0 : ptp::GeneralError;
    }
    // What's in a folder (`parent` 0: at the top of the storage).
    int handles(uint32_t storage, uint32_t parent, std::vector<uint32_t>& out) {
        std::vector<uint8_t> d;
        if (const int e = transact(ptp::GetObjectHandles, {storage, 0, parent ? parent : ptp::kRoot}, &d)) return e;
        ptp::Reader r(d);
        out = r.array<uint32_t>();
        return r.ok() ? 0 : ptp::GeneralError;
    }
    int object(uint32_t handle, ptp::ObjectInfo& out) {
        std::vector<uint8_t> d;
        if (const int e = transact(ptp::GetObjectInfo, {handle}, &d)) return e;
        return ptp::parseObjectInfo(d, out) ? 0 : ptp::GeneralError;
    }
    // A file's bytes, as they come; `sink` false: stop (the rest is read and let go, as the
    // device sends it anyway), and ECANCELED.
    int download(uint32_t handle, const std::function<bool(const uint8_t*, size_t)>& sink) {
        bool wanted = true;
        const int e = transact(ptp::GetObject, {handle}, nullptr, nullptr, 0, [&](const uint8_t* p, size_t n) {
            if (wanted && !sink(p, n)) wanted = false;
        });
        if (e) return e;
        return wanted ? 0 : -ECANCELED;
    }
    // A new file of `size` bytes in a folder (`parent` 0: the top); `source` fills what it's
    // given and returns how much (0: the file ended early: -EIO).
    int upload(uint32_t storage, uint32_t parent, const std::string& name, uint64_t size,
               const std::function<size_t(uint8_t*, size_t)>& source, uint32_t& made) {
        if (const int e = sendInfo(storage, parent, name, size, false, made)) return e;
        return transact(ptp::SendObject, {}, nullptr, &source, size);
    }
    int makeFolder(uint32_t storage, uint32_t parent, const std::string& name, uint32_t& made) {
        return sendInfo(storage, parent, name, 0, true, made);
    }
    int remove(uint32_t handle) { return transact(ptp::DeleteObject, {handle, 0}); }

private:
    int sendInfo(uint32_t storage, uint32_t parent, const std::string& name, uint64_t size, bool folder, uint32_t& made) {
        const auto info = ptp::objectInfoFor(name, size, folder, storage, parent ? parent : ptp::kRoot);
        size_t at = 0;
        const std::function<size_t(uint8_t*, size_t)> give = [&](uint8_t* p, size_t n) {
            const size_t k = std::min(n, info.size() - at);
            std::memcpy(p, info.data() + at, k);
            at += k;
            return k;
        };
        std::vector<uint32_t> back;
        if (const int e = transact(ptp::SendObjectInfo, {storage, parent ? parent : ptp::kRoot}, nullptr, &give, info.size(), {}, &back)) return e;
        if (back.size() < 3) return ptp::GeneralError;
        made = back[2];
        return 0;
    }

    // One transaction: the command; what's sent (`out`, `size` bytes) or what comes (into `in`,
    // or given to `each` as it comes); the response, whose parameters go to `params`.
    int transact(uint16_t op, const std::vector<uint32_t>& args, std::vector<uint8_t>* in = nullptr,
                 const std::function<size_t(uint8_t*, size_t)>* out = nullptr, uint64_t size = 0,
                 const std::function<void(const uint8_t*, size_t)>& each = {}, std::vector<uint32_t>* params = nullptr) {
        const uint32_t t = transaction_++;
        if (transaction_ == 0xFFFFFFFF) transaction_ = 1;
        const auto cmd = ptp::container(ptp::Type::Command, op, t, args);
        if (const int e = link_.write(cmd.data(), cmd.size())) return e;
        if (out) { if (const int e = send(op, t, *out, size)) return e; }

        ptp::Container c;
        bool data_done = false;
        for (int tries = 0; tries < 4; ++tries) {
            int n;
            if (!held_.empty()) {                                    // (what came where a zero-length packet might have)
                std::memcpy(buf_.data(), held_.data(), held_.size());
                n = static_cast<int>(held_.size());
                held_.clear();
            } else n = link_.read(buf_.data(), buf_.size(), kWait);
            if (n < 0) return n;
            if (n == 0) continue;                                    // (a zero-length packet left over)
            if (!ptp::parse(buf_.data(), static_cast<size_t>(n), c)) return ptp::GeneralError;
            if (c.transaction != t) continue;                        // (a late answer to one before)
            if (c.type == ptp::Type::Data) {
                if (data_done || out) return ptp::GeneralError;
                if (const int e = receive(c, static_cast<size_t>(n), in, each)) return e;
                data_done = true;
                tries = 0;
                continue;
            }
            if (c.type != ptp::Type::Response) continue;             // (an event on the wrong pipe)
            if (params) *params = c.params;
            return c.code == ptp::Ok ? 0 : c.code;
        }
        return ptp::GeneralError;
    }

    // A data phase coming in: `first` bytes of it are in buf_ already.
    int receive(const ptp::Container& c, size_t first, std::vector<uint8_t>* in, const std::function<void(const uint8_t*, size_t)>& each) {
        const bool known = c.length != ptp::kUnknownLength;
        if (known && c.length < ptp::kHeader) return ptp::GeneralError;
        const uint64_t want = known ? c.length - ptp::kHeader : 0;
        if (in) { in->clear(); if (known && want > kMostListing) return ptp::GeneralError; }
        uint64_t got = 0;
        auto take = [&](const uint8_t* p, size_t n) -> int {
            if (known && got + n > want) return ptp::GeneralError;   // more than it said
            got += n;
            if (in) {
                if (in->size() + n > kMostListing) return ptp::GeneralError;
                in->insert(in->end(), p, p + n);
            }
            if (each && n) each(p, n);
            return 0;
        };
        if (const int e = take(buf_.data() + ptp::kHeader, first - ptp::kHeader)) return e;
        bool full = first == buf_.size();                            // the last read wasn't ended by a short packet
        while (known ? got < want : full) {
            const int n = link_.read(buf_.data(), buf_.size(), kWait);
            if (n < 0) return n;
            if (const int e = take(buf_.data(), static_cast<size_t>(n))) return e;
            full = static_cast<size_t>(n) == buf_.size();
            if (!known && n == 0) break;
        }
        // A whole number of packets ends with a zero-length one, if the device sends it; one
        // that doesn't sends its response next, kept for transact().
        if (known && full && (ptp::kHeader + want) % link_.packet() == 0) {
            const int n = link_.read(buf_.data(), buf_.size(), 1000);
            if (n > 0) held_.assign(buf_.begin(), buf_.begin() + n);
        }
        return 0;
    }

    // A data phase going out: the header and the start of it in the same transfer (some
    // devices want that), whole packets, then a zero-length one if it ended on a packet.
    int send(uint16_t op, uint32_t t, const std::function<size_t(uint8_t*, size_t)>& out, uint64_t size) {
        const auto head = ptp::dataHeader(op, t, size);
        std::memcpy(buf_.data(), head.data(), head.size());
        uint64_t left = size;
        size_t fill = head.size();
        for (;;) {
            while (fill < buf_.size() && left > 0) {
                const size_t k = out(buf_.data() + fill, static_cast<size_t>(std::min<uint64_t>(left, buf_.size() - fill)));
                if (k == 0) return -EIO;                             // the file ended before its size
                fill += k;
                left -= k;
            }
            if (const int e = link_.write(buf_.data(), fill)) return e;
            if (left == 0) break;
            fill = 0;
        }
        if ((ptp::kHeader + size) % link_.packet() == 0) return link_.write(buf_.data(), 0);
        return 0;
    }

    Link& link_;
    std::vector<uint8_t> buf_, held_;
    uint32_t transaction_ = 0;
    bool open_ = false;
    ptp::DeviceInfo info_;
};

}  // namespace fbx::xserver::mtp
