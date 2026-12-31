#pragma once
// SMB 2 and 3's requests for what Files does with a shared folder, and their answers read
// (MS-SMB2 2.2.5 to 2.2.40, written from Microsoft's published specification). MIT.
//
// A request is header + body: request(h, body). An answer is read from the whole message, the
// header included, and is nothing if it isn't what was asked for or points outside itself.

#include "smb2.h"

#include <cerrno>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::smb {

// UTF-8 ↔ UTF-16LE for names (paths use "\", as SMB wants them).
inline Bytes utf16le(std::string_view s) {
    Bytes out;
    const auto put = [&](uint32_t u) { out.push_back(static_cast<uint8_t>(u)); out.push_back(static_cast<uint8_t>(u >> 8)); };
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0) { cp = c & 0x07; n = 4; }
        else if (c >= 0xE0) { cp = c & 0x0F; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
        if (i + n > s.size()) { cp = 0xFFFD; n = 1; }
        else for (size_t k = 1; k < n; ++k) cp = cp << 6 | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        i += n;
        if (cp == '/') cp = '\\';
        if (cp >= 0x10000) { cp -= 0x10000; put(0xD800 | cp >> 10); put(0xDC00 | (cp & 0x3FF)); }
        else put(cp);
    }
    return out;
}

inline std::string utf8(const uint8_t* p, size_t n) {
    std::string out;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t u = p[i] | p[i + 1] << 8;
        if (u >= 0xD800 && u < 0xDC00 && i + 3 < n) {
            const uint32_t lo = p[i + 2] | p[i + 3] << 8;
            if (lo >= 0xDC00 && lo < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
        }
        if (u >= 0xD800 && u < 0xE000) u = 0xFFFD;
        if (u < 0x80) out += static_cast<char>(u);
        else if (u < 0x800) { out += static_cast<char>(0xC0 | u >> 6); out += static_cast<char>(0x80 | (u & 0x3F)); }
        else if (u < 0x10000) { out += static_cast<char>(0xE0 | u >> 12); out += static_cast<char>(0x80 | (u >> 6 & 0x3F)); out += static_cast<char>(0x80 | (u & 0x3F)); }
        else { out += static_cast<char>(0xF0 | u >> 18); out += static_cast<char>(0x80 | (u >> 12 & 0x3F)); out += static_cast<char>(0x80 | (u >> 6 & 0x3F)); out += static_cast<char>(0x80 | (u & 0x3F)); }
    }
    return out;
}

// Names here can have what Windows doesn't allow in one: "12:45.png", "why?.txt". They travel with
// letters of Unicode's private range in place of those, as Macs send them and Linux can ("Services
// for Macintosh"): U+F020–F027 for these, and U+F028, U+F029 for a space or a dot at the end.
inline constexpr std::string_view kNotInWindows = "\"*:<>?\\|";
inline std::string wireName(std::string_view name) {
    std::string out;
    if (name == "." || name == "..") return std::string(name);
    for (size_t i = 0; i < name.size(); ++i) {
        const bool last = i + 1 == name.size();
        size_t k = kNotInWindows.find(name[i]);
        if (last && name[i] == ' ') k = 8;
        if (last && name[i] == '.') k = 9;
        if (k == std::string_view::npos) out += name[i];
        else (out += "\xEF\x80") += static_cast<char>(0xA0 + k);
    }
    return out;
}
// Back again. (What comes of it may be "." or "..": whoever asks looks.)
inline std::string nameFromWire(std::string_view name) {
    std::string out;
    for (size_t i = 0; i < name.size(); ++i) {
        const size_t k = name.substr(i, 2) == "\xEF\x80" && i + 2 < name.size() ? static_cast<size_t>(static_cast<unsigned char>(name[i + 2])) - 0xA0 : 99;
        if (k < 8) out += kNotInWindows[k];
        else if (k < 10 && i + 3 == name.size()) out += k == 8 ? ' ' : '.';
        else { out += name[i]; continue; }
        i += 2;
    }
    return out;
}
// Each part of a path of ours ("/" between).
inline std::string wirePath(std::string_view path) {
    std::string out;
    for (size_t from = 0;;) {
        const size_t end = std::min(path.find('/', from), path.size());
        out += wireName(path.substr(from, end - from));
        if (end == path.size()) return out;
        out += '/';
        from = end + 1;
    }
}

// Windows' FILETIME (100 ns since 1601) → Unix seconds.
inline int64_t unixTime(uint64_t ft) {
    if (ft < 116444736000000000ull) return 0;
    return static_cast<int64_t>((ft - 116444736000000000ull) / 10000000ull);
}

// What a status means to Files, as errno.
enum : uint32_t {
    kStatusNoMoreFiles = 0x80000006, kStatusBufferOverflow = 0x80000005, kStatusEndOfFile = 0xC0000011,
    kStatusNotFound = 0xC0000034, kStatusPathNotFound = 0xC000003A, kStatusCollision = 0xC0000035,
    kStatusSharing = 0xC0000043, kStatusDiskFull = 0xC000007F, kStatusIsDirectory = 0xC00000BA,
    kStatusNotDirectory = 0xC0000103, kStatusNotEmpty = 0xC0000101, kStatusBadShare = 0xC00000CC,
    kStatusNameDeleted = 0xC00000C9, kStatusSessionDeleted = 0xC0000203, kStatusExpired = 0xC000035C,
    kStatusInvalidName = 0xC0000033, kStatusWrongPassword = 0xC000006A, kStatusAccountDisabled = 0xC0000072,
    kStatusPasswordExpired = 0xC0000071, kStatusCannotDelete = 0xC0000121,
};
inline int errnoOf(uint32_t status) {
    switch (status) {
    case kStatusOk: return 0;
    case kStatusNotFound: case kStatusPathNotFound: case kStatusBadShare: return ENOENT;
    case kStatusCollision: return EEXIST;
    case kStatusAccessDenied: case kStatusCannotDelete: return EACCES;
    case kStatusSharing: return EBUSY;
    case kStatusDiskFull: return ENOSPC;
    case kStatusIsDirectory: return EISDIR;
    case kStatusNotDirectory: return ENOTDIR;
    case kStatusNotEmpty: return ENOTEMPTY;
    case kStatusInvalidName: return EINVAL;
    case kStatusLogonFailure: case kStatusWrongPassword: case kStatusAccountDisabled: case kStatusPasswordExpired: return EPERM;
    case kStatusNameDeleted: case kStatusSessionDeleted: case kStatusExpired: return ENOTCONN;
    default: return EIO;
    }
}

inline Bytes request(const Header& h, const Bytes& body) {
    Bytes b = header(h);
    b.insert(b.end(), body.begin(), body.end());
    return b;
}

namespace detail {
// The answer's body, if the message is the answer to `command` with a status allowed.
inline const uint8_t* body(const uint8_t* p, size_t n, uint16_t command, uint16_t size, std::optional<Header>& h,
                           std::initializer_list<uint32_t> ok = {kStatusOk}) {
    h = readHeader(p, n);
    if (!h || h->command != command || !(h->flags & kFlagResponse)) return nullptr;
    bool allowed = false;
    for (const uint32_t s : ok) allowed = allowed || h->status == s;
    if (!allowed || n < kHeader + 8) return nullptr;
    if (wire::get16(p + kHeader) != size) return nullptr;
    return p + kHeader;
}
inline bool inside(size_t at, size_t len, size_t n) { return at <= n && len <= n - at; }
}  // namespace detail

struct Status { uint32_t status; int error() const { return errnoOf(status); } };

// An error answer (2.2.2): the status, for any command.
inline std::optional<Status> statusOf(const uint8_t* p, size_t n) {
    const auto h = readHeader(p, n);
    if (!h || !(h->flags & kFlagResponse)) return std::nullopt;
    return Status{h->status};
}

// ── SESSION_SETUP (2.2.5, 2.2.6) ─────────────────────────────────────────────────────────────────

inline Bytes sessionSetup(const Bytes& token) {
    using namespace wire;
    Bytes b;
    put16(b, 25);
    b.push_back(0);
    b.push_back(kSigningEnabled);
    put32(b, 0);
    put32(b, 0);
    put16(b, kHeader + 24);
    put16(b, static_cast<uint16_t>(token.size()));
    put64(b, 0);
    b.insert(b.end(), token.begin(), token.end());
    return b;
}
enum : uint16_t { kSessionGuest = 1, kSessionNull = 2, kSessionEncrypt = 4 };
struct SessionAnswer { uint32_t status; uint64_t session; uint16_t flags; Bytes token; };
inline std::optional<SessionAnswer> sessionSetupAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kSessionSetup, 9, h, {kStatusOk, kStatusMoreProcessing});
    if (!r) return std::nullopt;
    SessionAnswer a{h->status, h->session, wire::get16(r + 2), {}};
    const uint16_t at = wire::get16(r + 4), len = wire::get16(r + 6);
    if (len) {
        if (!detail::inside(at, len, n)) return std::nullopt;
        a.token.assign(p + at, p + at + len);
    }
    return a;
}

// ── TREE_CONNECT (2.2.9, 2.2.10) ─────────────────────────────────────────────────────────────────

inline Bytes treeConnect(std::string_view unc) {   // "\\server\share"
    using namespace wire;
    const Bytes path = utf16le(unc);
    Bytes b;
    put16(b, 9);
    put16(b, 0);
    put16(b, kHeader + 8);
    put16(b, static_cast<uint16_t>(path.size()));
    b.insert(b.end(), path.begin(), path.end());
    return b;
}
enum : uint8_t { kShareDisk = 1, kSharePipe = 2, kSharePrint = 3 };
enum : uint32_t { kShareEncrypt = 0x8000 };
struct Tree { uint32_t id; uint8_t type; uint32_t flags; uint32_t access; };
inline std::optional<Tree> treeConnectAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kTreeConnect, 16, h);
    if (!r || n < kHeader + 16) return std::nullopt;
    return Tree{h->tree, r[2], wire::get32(r + 4), wire::get32(r + 12)};
}

// ── CREATE (2.2.13, 2.2.14): opening a file or folder, or making one ─────────────────────────────

struct FileId { uint64_t persistent = 0, volatile_ = 0; };
enum : uint32_t {
    kReadData = 0x1, kWriteData = 0x2, kAppend = 0x4, kReadAttributes = 0x80, kWriteAttributes = 0x100,
    kDelete = 0x10000, kSynchronize = 0x100000, kGenericRead = 0x80000000, kGenericWrite = 0x40000000,
};
enum : uint32_t { kShareRead = 1, kShareWrite = 2, kShareDelete = 4 };
enum : uint32_t { kSupersede = 0, kOpen = 1, kCreateNew = 2, kOpenIf = 3, kOverwrite = 4, kOverwriteIf = 5 };
// (kOpenLink: a link itself, a junction or the like, not what it points at.)
enum : uint32_t { kDirectoryFile = 0x1, kNonDirectoryFile = 0x40, kOpenLink = 0x00200000 };
enum : uint32_t { kAttrDirectory = 0x10, kAttrHidden = 0x2, kAttrNormal = 0x80 };

struct Open {
    std::string path;             // inside the share, no leading "\" ("" is its top)
    uint32_t access = kReadData | kReadAttributes | kSynchronize;
    uint32_t disposition = kOpen;
    uint32_t options = 0;
    uint32_t attributes = 0;
};
inline Bytes create(const Open& o) {
    using namespace wire;
    Bytes name = utf16le(wirePath(o.path));
    Bytes b;
    put16(b, 57);
    b.push_back(0);                // SecurityFlags
    b.push_back(0);                // no oplock
    put32(b, 2);                   // impersonation
    put64(b, 0);
    put64(b, 0);
    put32(b, o.access);
    put32(b, o.attributes);
    put32(b, kShareRead | kShareWrite | kShareDelete);
    put32(b, o.disposition);
    put32(b, o.options);
    put16(b, kHeader + 56);
    put16(b, static_cast<uint16_t>(name.size()));
    put32(b, 0);
    put32(b, 0);
    if (name.empty()) name.push_back(0);   // (the buffer is never empty)
    b.insert(b.end(), name.begin(), name.end());
    return b;
}
struct Info {
    int64_t created = 0, accessed = 0, written = 0, changed = 0;
    uint64_t size = 0, allocated = 0;
    uint32_t attributes = 0;
    bool folder() const { return attributes & kAttrDirectory; }
};
struct Opened { FileId id; Info info; uint32_t action; };
inline std::optional<Opened> createAnswer(const uint8_t* p, size_t n) {
    using namespace wire;
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kCreate, 89, h);
    if (!r || n < kHeader + 88) return std::nullopt;
    Opened o;
    o.action = get32(r + 4);
    o.info.created = unixTime(get64(r + 8));
    o.info.accessed = unixTime(get64(r + 16));
    o.info.written = unixTime(get64(r + 24));
    o.info.changed = unixTime(get64(r + 32));
    o.info.allocated = get64(r + 40);
    o.info.size = get64(r + 48);
    o.info.attributes = get32(r + 56);
    o.id = {get64(r + 64), get64(r + 72)};
    return o;
}

// ── CLOSE (2.2.15) ───────────────────────────────────────────────────────────────────────────────

inline Bytes closeRequest(const FileId& f) {
    using namespace wire;
    Bytes b;
    put16(b, 24);
    put16(b, 0);
    put32(b, 0);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    return b;
}

// ── READ (2.2.19, 2.2.20) ────────────────────────────────────────────────────────────────────────

inline Bytes readRequest(const FileId& f, uint64_t offset, uint32_t length) {
    using namespace wire;
    Bytes b;
    put16(b, 49);
    b.push_back(0x50);
    b.push_back(0);
    put32(b, length);
    put64(b, offset);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    put32(b, 0);
    put32(b, 0);
    put32(b, 0);
    put16(b, 0);
    put16(b, 0);
    b.push_back(0);
    return b;
}
// The bytes read; empty at the end of the file (STATUS_END_OF_FILE).
inline std::optional<Bytes> readAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const auto hd = readHeader(p, n);
    if (hd && hd->command == kRead && hd->status == kStatusEndOfFile) return Bytes{};
    const uint8_t* r = detail::body(p, n, kRead, 17, h, {kStatusOk, kStatusBufferOverflow});   // (a pipe: more to come)
    if (!r || n < kHeader + 16) return std::nullopt;
    const uint8_t at = r[2];
    const uint32_t len = wire::get32(r + 4);
    if (!detail::inside(at, len, n)) return std::nullopt;
    return Bytes(p + at, p + at + len);
}

// ── WRITE (2.2.21, 2.2.22) ───────────────────────────────────────────────────────────────────────

inline Bytes writeRequest(const FileId& f, uint64_t offset, const uint8_t* data, size_t n) {
    using namespace wire;
    Bytes b;
    put16(b, 49);
    put16(b, kHeader + 48);
    put32(b, static_cast<uint32_t>(n));
    put64(b, offset);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    put32(b, 0);
    put32(b, 0);
    put16(b, 0);
    put16(b, 0);
    put32(b, 0);
    b.insert(b.end(), data, data + n);
    return b;
}
inline std::optional<uint32_t> writeAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kWrite, 17, h);
    if (!r || n < kHeader + 16) return std::nullopt;
    return wire::get32(r + 4);
}

// ── QUERY_DIRECTORY (2.2.33, 2.2.34): a folder's entries, FileDirectoryInformation ───────────────

enum : uint8_t { kFileDirectoryInformation = 1, kRestartScans = 1 };
inline Bytes queryDirectory(const FileId& f, bool restart, uint32_t room = 64 * 1024) {
    using namespace wire;
    const Bytes pattern = utf16le("*");
    Bytes b;
    put16(b, 33);
    b.push_back(kFileDirectoryInformation);
    b.push_back(restart ? kRestartScans : 0);
    put32(b, 0);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    put16(b, kHeader + 32);
    put16(b, static_cast<uint16_t>(pattern.size()));
    put32(b, room);
    b.insert(b.end(), pattern.begin(), pattern.end());
    return b;
}
struct Entry { std::string name; Info info; };
// The entries in one answer; an empty list with `done` at STATUS_NO_MORE_FILES. "." and ".."
// are left out.
struct Listing { std::vector<Entry> entries; bool done = false; };
inline std::optional<Listing> queryDirectoryAnswer(const uint8_t* p, size_t n) {
    using namespace wire;
    const auto hd = readHeader(p, n);
    if (hd && hd->command == kQueryDirectory && hd->status == kStatusNoMoreFiles) return Listing{{}, true};
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kQueryDirectory, 9, h);
    if (!r) return std::nullopt;
    const uint16_t at = get16(r + 2);
    const uint32_t len = get32(r + 4);
    if (!detail::inside(at, len, n)) return std::nullopt;
    Listing l;
    const uint8_t* buf = p + at;
    for (size_t off = 0; off + 64 <= len;) {
        const uint8_t* e = buf + off;
        const uint32_t next = get32(e), name_len = get32(e + 60);
        if (name_len > len - off - 64) return std::nullopt;
        Entry en;
        en.name = nameFromWire(utf8(e + 64, name_len));
        en.info.created = unixTime(get64(e + 8));
        en.info.accessed = unixTime(get64(e + 16));
        en.info.written = unixTime(get64(e + 24));
        en.info.changed = unixTime(get64(e + 32));
        en.info.size = get64(e + 40);
        en.info.allocated = get64(e + 48);
        en.info.attributes = get32(e + 56);
        if (en.name != "." && en.name != "..") l.entries.push_back(std::move(en));
        if (next == 0) break;
        if (next < 64 || next > len - off) return std::nullopt;
        off += next;
    }
    return l;
}

// ── QUERY_INFO (2.2.37, 2.2.38): the room on the share (FileFsFullSizeInformation) ───────────────

enum : uint8_t { kInfoFile = 1, kInfoFilesystem = 2 };
enum : uint8_t { kFsFullSize = 7 };
inline Bytes queryInfo(const FileId& f, uint8_t type, uint8_t klass, uint32_t room = 4096) {
    using namespace wire;
    Bytes b;
    put16(b, 41);
    b.push_back(type);
    b.push_back(klass);
    put32(b, room);
    put16(b, 0);
    put16(b, 0);
    put32(b, 0);
    put32(b, 0);
    put32(b, 0);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    b.push_back(0);
    return b;
}
inline std::optional<Bytes> queryInfoAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kQueryInfo, 9, h);
    if (!r) return std::nullopt;
    const uint16_t at = wire::get16(r + 2);
    const uint32_t len = wire::get32(r + 4);
    if (!detail::inside(at, len, n)) return std::nullopt;
    return Bytes(p + at, p + at + len);
}
struct Room { uint64_t total = 0, free = 0; };
inline std::optional<Room> fullSize(const Bytes& b) {
    using namespace wire;
    if (b.size() < 32) return std::nullopt;
    const uint64_t unit = static_cast<uint64_t>(get32(&b[24])) * get32(&b[28]);
    return Room{get64(&b[0]) * unit, get64(&b[8]) * unit};
}

// ── SET_INFO (2.2.39): renaming, and deleting when closed ────────────────────────────────────────

enum : uint8_t { kFileRename = 10, kFileDisposition = 13, kFileEndOfFile = 20 };
inline Bytes setInfo(const FileId& f, uint8_t klass, const Bytes& data) {
    using namespace wire;
    Bytes b;
    put16(b, 33);
    b.push_back(kInfoFile);
    b.push_back(klass);
    put32(b, static_cast<uint32_t>(data.size()));
    put16(b, kHeader + 32);
    put16(b, 0);
    put32(b, 0);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    b.insert(b.end(), data.begin(), data.end());
    return b;
}
inline Bytes renameTo(std::string_view path, bool replace) {   // (the new path from the share's top)
    using namespace wire;
    const Bytes name = utf16le(wirePath(path));
    Bytes b;
    b.push_back(replace ? 1 : 0);
    b.insert(b.end(), 7, 0);
    put64(b, 0);
    put32(b, static_cast<uint32_t>(name.size()));
    b.insert(b.end(), name.begin(), name.end());
    return b;
}
inline Bytes deleteOnClose() { return Bytes{1}; }
inline Bytes endOfFile(uint64_t size) { Bytes b; wire::put64(b, size); return b; }

}  // namespace fbx::xserver::smb
