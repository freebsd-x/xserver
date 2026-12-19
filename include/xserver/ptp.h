#pragma once

// PTP (ISO 15740) and MTP, the part of it a phone's or camera's files need: the USB
// container, the data sets (device, storage, object), PTP strings. Our own (MIT), from the
// published specification: PTP over USB ("Still Image Capture Device Definition", USB-IF)
// and MTP 1.1. Pure: everything a device sends is read with bounds checks, and a short or
// odd answer is an error, never a read past the end.

#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::ptp {

// Container types (USB bulk transport).
enum class Type : uint16_t { Command = 1, Data = 2, Response = 3, Event = 4 };

// Operations used.
enum Op : uint16_t {
    GetDeviceInfo = 0x1001, OpenSession = 0x1002, CloseSession = 0x1003, GetStorageIDs = 0x1004,
    GetStorageInfo = 0x1005, GetObjectHandles = 0x1007, GetObjectInfo = 0x1008, GetObject = 0x1009,
    DeleteObject = 0x100B, SendObjectInfo = 0x100C, SendObject = 0x100D,
};

// Responses.
enum Rc : uint16_t {
    Ok = 0x2001, GeneralError = 0x2002, SessionNotOpen = 0x2003, InvalidTransaction = 0x2004,
    NotSupported = 0x2005, IncompleteTransfer = 0x2007, InvalidStorageId = 0x2008, InvalidObjectHandle = 0x2009,
    StoreFull = 0x200C, ObjectWriteProtected = 0x200D, StoreReadOnly = 0x200E, AccessDenied = 0x200F,
    PartialDeletion = 0x2012, StoreNotAvailable = 0x2013, InvalidParentObject = 0x201A, DeviceBusy = 0x2019,
    SessionAlreadyOpen = 0x201E, TransactionCancelled = 0x201F,
};

inline constexpr uint16_t kFormatUndefined = 0x3000;     // a file of no particular kind
inline constexpr uint16_t kFormatAssociation = 0x3001;   // a folder
inline constexpr uint32_t kRoot = 0xFFFFFFFF;            // GetObjectHandles: what's at the top
inline constexpr uint32_t kHeader = 12;                  // a container's header
inline constexpr uint32_t kUnknownLength = 0xFFFFFFFF;   // a data container over 4 GB

// ── Reading and writing ─────────────────────────────────────────────────────

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    explicit Reader(const std::vector<uint8_t>& v) : Reader(v.data(), v.size()) {}
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] size_t left() const { return ok_ ? n_ - at_ : 0; }
    template <typename T> T num() {
        T v{};
        if (!take(sizeof(T))) return v;
        for (size_t i = 0; i < sizeof(T); ++i) v = static_cast<T>(v | static_cast<T>(static_cast<T>(p_[at_ - sizeof(T) + i]) << (8 * i)));
        return v;
    }
    uint8_t u8() { return num<uint8_t>(); }
    uint16_t u16() { return num<uint16_t>(); }
    uint32_t u32() { return num<uint32_t>(); }
    uint64_t u64() { return num<uint64_t>(); }
    // A PTP string: a count of UTF-16 units (the ending 0 included; 0: empty), then them.
    std::string string() {
        const uint8_t count = u8();
        if (!ok_ || count == 0) return {};
        std::u16string u;
        for (uint8_t i = 0; i < count && ok_; ++i) u.push_back(static_cast<char16_t>(u16()));
        while (!u.empty() && u.back() == 0) u.pop_back();
        return ok_ ? utf8(u) : std::string{};
    }
    // An array: a count, then that many. (Never more than what's there could hold.)
    template <typename T> std::vector<T> array() {
        const uint32_t count = u32();
        std::vector<T> out;
        if (!ok_ || count > left() / sizeof(T)) { ok_ = false; return out; }
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) out.push_back(num<T>());
        return out;
    }
    static std::string utf8(const std::u16string& u) {
        std::string out;
        for (size_t i = 0; i < u.size(); ++i) {
            uint32_t c = u[i];
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < u.size() && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000)
                c = 0x10000 + ((c - 0xD800) << 10) + (u[++i] - 0xDC00);
            else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;                       // a lone half
            if (c < 0x80) out += static_cast<char>(c);
            else if (c < 0x800) { out += static_cast<char>(0xC0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) { out += static_cast<char>(0xE0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
            else { out += static_cast<char>(0xF0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out += static_cast<char>(0x80 | (c & 0x3F)); }
        }
        return out;
    }

private:
    bool take(size_t k) {
        if (!ok_ || n_ - at_ < k) { ok_ = false; return false; }
        at_ += k;
        return true;
    }
    const uint8_t* p_;
    size_t n_, at_ = 0;
    bool ok_ = true;
};

class Writer {
public:
    template <typename T> Writer& num(T v) {
        for (size_t i = 0; i < sizeof(T); ++i) b.push_back(static_cast<uint8_t>((static_cast<uint64_t>(v) >> (8 * i)) & 0xFF));
        return *this;
    }
    Writer& u8(uint8_t v) { return num(v); }
    Writer& u16(uint16_t v) { return num(v); }
    Writer& u32(uint32_t v) { return num(v); }
    Writer& u64(uint64_t v) { return num(v); }
    // UTF-8 in; at most 254 units and the ending 0 (a PTP string's limit).
    Writer& string(std::string_view s) {
        std::u16string u = utf16(s);
        if (u.size() > 254) u.resize(254);
        if (!u.empty() && u.back() >= 0xD800 && u.back() < 0xDC00) u.pop_back();   // (not half a pair)
        if (u.empty()) return u8(0);
        u8(static_cast<uint8_t>(u.size() + 1));
        for (char16_t c : u) u16(static_cast<uint16_t>(c));
        return u16(0);
    }
    static std::u16string utf16(std::string_view s) {
        std::u16string u;
        for (size_t i = 0; i < s.size();) {
            const auto b = static_cast<unsigned char>(s[i]);
            uint32_t c = 0xFFFD;
            size_t n = 1;
            if (b < 0x80) c = b;
            else if ((b >> 5) == 0x6) n = 2, c = b & 0x1F;
            else if ((b >> 4) == 0xE) n = 3, c = b & 0x0F;
            else if ((b >> 3) == 0x1E) n = 4, c = b & 0x07;
            else n = 0;
            if (n == 0 || i + n > s.size()) { u.push_back(0xFFFD); ++i; continue; }
            bool fine = true;
            for (size_t k = 1; k < n; ++k) {
                const auto x = static_cast<unsigned char>(s[i + k]);
                if ((x >> 6) != 0x2) { fine = false; break; }
                c = (c << 6) | (x & 0x3F);
            }
            if (!fine) { u.push_back(0xFFFD); ++i; continue; }
            if (c >= 0x10000) { c -= 0x10000; u.push_back(static_cast<char16_t>(0xD800 + (c >> 10))); u.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF))); }
            else u.push_back(static_cast<char16_t>(c));
            i += n;
        }
        return u;
    }
    std::vector<uint8_t> b;
};

// ── Containers ──────────────────────────────────────────────────────────────

struct Container {
    uint32_t length = 0;      // the whole of it, header included; kUnknownLength: over 4 GB
    Type     type = Type::Command;
    uint16_t code = 0;
    uint32_t transaction = 0;
    std::vector<uint32_t> params;   // (a command's or a response's: up to five)
};

// A command or a response: its header and parameters.
inline std::vector<uint8_t> container(Type type, uint16_t code, uint32_t transaction, const std::vector<uint32_t>& params = {}) {
    Writer w;
    w.u32(static_cast<uint32_t>(kHeader + 4 * params.size())).u16(static_cast<uint16_t>(type)).u16(code).u32(transaction);
    for (uint32_t p : params) w.u32(p);
    return w.b;
}
// A data container's header, `size` bytes to follow.
inline std::vector<uint8_t> dataHeader(uint16_t code, uint32_t transaction, uint64_t size) {
    Writer w;
    const uint64_t whole = size + kHeader;
    w.u32(whole > 0xFFFFFFFEull ? kUnknownLength : static_cast<uint32_t>(whole)).u16(static_cast<uint16_t>(Type::Data)).u16(code).u32(transaction);
    return w.b;
}
// The header (and a response's or command's parameters) at the start of `b`.
inline bool parse(const uint8_t* b, size_t n, Container& c) {
    if (n < kHeader) return false;
    Reader r(b, n);
    c.length = r.u32();
    const uint16_t t = r.u16();
    if (t < 1 || t > 4) return false;
    c.type = static_cast<Type>(t);
    c.code = r.u16();
    c.transaction = r.u32();
    c.params.clear();
    if (c.length != kUnknownLength && c.length < kHeader) return false;
    if (c.type == Type::Command || c.type == Type::Response || c.type == Type::Event) {
        if (c.length > n || (c.length - kHeader) % 4 != 0 || c.length > kHeader + 4 * 5) return false;
        for (uint32_t i = kHeader; i < c.length; i += 4) c.params.push_back(r.u32());
    }
    return r.ok();
}

// ── Data sets ───────────────────────────────────────────────────────────────

struct DeviceInfo {
    uint16_t standard = 0;
    uint32_t vendor_extension = 0;
    std::string extension, manufacturer, model, version, serial;
    std::vector<uint16_t> operations, formats;
    [[nodiscard]] bool supports(uint16_t op) const {
        for (uint16_t o : operations) if (o == op) return true;
        return false;
    }
    [[nodiscard]] bool mtp() const { return vendor_extension == 6 || extension.find("microsoft.com") != std::string::npos; }
};
inline bool parseDeviceInfo(const std::vector<uint8_t>& d, DeviceInfo& out) {
    Reader r(d);
    out.standard = r.u16();
    out.vendor_extension = r.u32();
    (void)r.u16();                                   // its version
    out.extension = r.string();
    (void)r.u16();                                   // functional mode
    out.operations = r.array<uint16_t>();
    (void)r.array<uint16_t>();                       // events
    (void)r.array<uint16_t>();                       // device properties
    (void)r.array<uint16_t>();                       // capture formats
    out.formats = r.array<uint16_t>();
    out.manufacturer = r.string();
    out.model = r.string();
    out.version = r.string();
    out.serial = r.string();
    return r.ok();
}

struct StorageInfo {
    uint16_t type = 0, filesystem = 0, access = 0;   // access: 0 read-write, 1 read-only, 2 read-only with deleting
    uint64_t capacity = 0, free = 0;
    std::string description, label;
    [[nodiscard]] bool writable() const { return access == 0; }
};
inline bool parseStorageInfo(const std::vector<uint8_t>& d, StorageInfo& out) {
    Reader r(d);
    out.type = r.u16();
    out.filesystem = r.u16();
    out.access = r.u16();
    out.capacity = r.u64();
    out.free = r.u64();
    (void)r.u32();                                   // free, in objects
    out.description = r.string();
    out.label = r.string();
    return r.ok();
}

struct ObjectInfo {
    uint32_t storage = 0;
    uint16_t format = kFormatUndefined;
    uint16_t protection = 0;
    uint32_t size = 0;                               // 0xFFFFFFFF: 4 GB or more
    uint32_t parent = 0;                             // 0: at the top (as GetObjectHandles' kRoot)
    std::string name, captured, modified;
    [[nodiscard]] bool folder() const { return format == kFormatAssociation; }
};
inline bool parseObjectInfo(const std::vector<uint8_t>& d, ObjectInfo& out) {
    Reader r(d);
    out.storage = r.u32();
    out.format = r.u16();
    out.protection = r.u16();
    out.size = r.u32();
    (void)r.u16();                                   // thumbnail: format,
    (void)r.u32(); (void)r.u32(); (void)r.u32();     // size, width, height
    (void)r.u32(); (void)r.u32(); (void)r.u32();     // picture: width, height, depth
    out.parent = r.u32();
    (void)r.u16(); (void)r.u32(); (void)r.u32();     // association type, its description, sequence
    out.name = r.string();
    out.captured = r.string();
    out.modified = r.string();
    (void)r.string();                                // keywords
    return r.ok();
}
// What SendObjectInfo sends for a new file or folder.
inline std::vector<uint8_t> objectInfoFor(const std::string& name, uint64_t size, bool folder, uint32_t storage, uint32_t parent) {
    Writer w;
    w.u32(storage).u16(folder ? kFormatAssociation : kFormatUndefined).u16(0);
    w.u32(size > 0xFFFFFFFEull ? 0xFFFFFFFFu : static_cast<uint32_t>(size));
    w.u16(0).u32(0).u32(0).u32(0).u32(0).u32(0).u32(0);
    w.u32(parent).u16(folder ? 1 : 0).u32(0).u32(0);  // (association type 1: a folder)
    w.string(name).string("").string("").string("");
    return w.b;
}

// "20240115T103005" (or with ".5", "Z", "+0900"): its time, as local time; 0 if it isn't one.
inline int64_t timeOf(std::string_view s) {
    if (s.size() < 15 || s[8] != 'T') return 0;
    int v[6] = {};
    const int at[6][2] = {{0, 4}, {4, 2}, {6, 2}, {9, 2}, {11, 2}, {13, 2}};
    for (int i = 0; i < 6; ++i)
        for (int k = 0; k < at[i][1]; ++k) {
            const char c = s[static_cast<size_t>(at[i][0] + k)];
            if (c < '0' || c > '9') return 0;
            v[i] = v[i] * 10 + (c - '0');
        }
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 60) return 0;
    std::tm t{};
    t.tm_year = v[0] - 1900; t.tm_mon = v[1] - 1; t.tm_mday = v[2];
    t.tm_hour = v[3]; t.tm_min = v[4]; t.tm_sec = v[5]; t.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&t));
}

// In words, for the user.
inline const char* say(uint16_t rc) {
    switch (rc) {
    case Ok: return "";
    case StoreFull: return "There's no room left on it.";
    case ObjectWriteProtected: case StoreReadOnly: case AccessDenied: return "It doesn't allow that.";
    case StoreNotAvailable: case SessionNotOpen: return "It isn't available. Unlock it, and check it's set to File transfer.";
    case DeviceBusy: return "It's busy. Try again in a moment.";
    case InvalidObjectHandle: case InvalidParentObject: return "It isn't there any more.";
    case NotSupported: return "It can't do that.";
    default: return "It didn't work.";
    }
}

}  // namespace fbx::xserver::ptp
