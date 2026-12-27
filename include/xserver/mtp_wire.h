#pragma once

// Between the desktop and xmtp (one for each phone or camera that's open), over a stream
// socket: the desktop asks, xmtp says. Paths are the device's own: "" its top (a folder
// for each storage), "Internal shared storage/DCIM". A file's bytes come (Get) and go
// (Put) as Data frames, so xmtp has no files of the user's open, and needs none.
//
//   Hello                    → Reply: size_ how many storages; text: its model
//   List   [path]            → Reply: size_ entries: Entry, then its name and a NUL
//   Get    [path]            → Reply (size_: its size), Data…, End (rc_)
//   Put    [folder, name]    size_ bytes: Data… from the desktop (an End with rc_ ends it early) → Reply
//   Folder [folder, name]    → Reply
//   Remove [path]            → Reply
//   Space  [path]            → Reply: size_ free bytes where it is (0: not known)
//   SignIn [computer, folder, user, password]   size_ its port: xsmb's first ask, before Hello → Reply: size_ kShareWire
//     … with folder "": which ones the computer shares → Reply: the name of each. That's all it's asked, then
// rc_: 0, or an errno.

#include <cerrno>
#include <cstdint>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::mtpwire {

enum class Op : uint32_t { Hello = 1, List = 2, Get = 3, Put = 4, Folder = 5, Remove = 6, Space = 7, SignIn = 8 };
enum class What : uint32_t { Reply = 0, Data = 1, End = 2 };

inline constexpr uint32_t kMagic = 0x3150544D;          // "MTP1"
// What xsmb and the desktop say to each other, as a number: xsmb comes in a package of its own
// (freebsd-x-shares), and the two may be of different days. One more whenever anything here
// changes for it, SignIn and its Reply excepted: those stay, for the number to be read.
inline constexpr uint64_t kShareWire = 2;
inline constexpr uint32_t kMostText = 64 << 20;         // a listing's, at most
inline constexpr uint32_t kChunk = 1 << 20;             // a Data frame's, at most

struct Ask {
    uint32_t magic = kMagic;
    Op       op = Op::Hello;
    uint64_t size = 0;
    uint32_t len = 0, pad = 0;                          // then `len` bytes: strings, each ended by a NUL
};
struct Said {
    uint32_t magic = kMagic;
    What     what = What::Reply;
    int32_t  rc = 0;
    uint32_t len = 0;                                   // then `len` bytes
    uint64_t size = 0;
};
struct Entry {
    uint8_t  folder = 0, pad[7] = {};
    uint64_t size = 0;
    int64_t  mtime = 0;
};

// All of it, or false (the other end went, or `fd` is in trouble).
inline bool putAll(int fd, const void* p, size_t n) {
    for (auto at = static_cast<const char*>(p); n > 0;) {
        const ssize_t w = ::send(fd, at, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        at += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}
inline bool getAll(int fd, void* p, size_t n) {
    for (auto at = static_cast<char*>(p); n > 0;) {
        const ssize_t r = ::read(fd, at, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        at += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}
inline bool say(int fd, What what, int rc, uint64_t size = 0, const void* p = nullptr, size_t n = 0) {
    Said s;
    s.what = what;
    s.rc = rc;
    s.len = static_cast<uint32_t>(n);
    s.size = size;
    return putAll(fd, &s, sizeof(s)) && (n == 0 || putAll(fd, p, n));
}
inline bool hear(int fd, Said& s, std::vector<uint8_t>& body, uint32_t most = kMostText) {
    if (!getAll(fd, &s, sizeof(s)) || s.magic != kMagic || s.len > most) return false;
    body.resize(s.len);
    return s.len == 0 || getAll(fd, body.data(), s.len);
}
inline std::string strings(const std::vector<std::string>& all) {
    std::string out;
    for (const auto& s : all) out.append(s.c_str(), s.size() + 1);
    return out;
}
inline std::vector<std::string> split(const std::vector<uint8_t>& b) {
    std::vector<std::string> out;
    std::string at;
    for (uint8_t c : b) {
        if (c == 0) { out.push_back(std::move(at)); at.clear(); }
        else at += static_cast<char>(c);
    }
    return out;
}

}  // namespace fbx::xserver::mtpwire
