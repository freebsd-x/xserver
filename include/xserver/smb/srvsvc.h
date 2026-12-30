#pragma once
// A computer's list of shared folders: NetShareEnumAll (MS-SRVS 3.1.4.8, opnum 15) at level 1,
// over DCE/RPC (C706, MS-RPCE) through the "srvsvc" pipe on the IPC$ share. Written from the
// published specifications. MIT.
//
//   bind()                 → a DCE/RPC bind to srvsvc 3.0 with NDR
//   bound(pdu)             ← its answer accepted?
//   enumRequest(server)    → the call
//   Pdus p; p.add(bytes)   ← answers, perhaps in pieces; p.done() once the last has come
//   shareNames(p.stub)     → the disk shares, not the hidden ones ($ at the end, or special)
//
// IOCTL (MS-SMB2 2.2.31) carries a write and its answer in one go: FSCTL_PIPE_TRANSCEIVE.

#include "xserver/smb/smb2.h"
#include "xserver/smb/smb2_ops.h"

#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver::smb::rpc {

using namespace wire;

enum : uint8_t { kRequest = 0, kResponse = 2, kFault = 3, kBind = 11, kBindAck = 12, kBindNak = 13 };
enum : uint8_t { kFirst = 1, kLast = 2 };
constexpr uint16_t kMaxFrag = 4280;

// srvsvc's interface 4b324fc8-1670-01d3-1278-5a47bf6ee188 v3.0, and NDR 8a885d04-1ceb-11c9-9fe8-08002b104860 v2,
// as their bytes go on the wire (the first three parts little-endian).
inline const uint8_t kSrvsvc[16] = {0xc8, 0x4f, 0x32, 0x4b, 0x70, 0x16, 0xd3, 0x01, 0x12, 0x78, 0x5a, 0x47, 0xbf, 0x6e, 0xe1, 0x88};
inline const uint8_t kNdr[16] = {0x04, 0x5d, 0x88, 0x8a, 0xeb, 0x1c, 0xc9, 0x11, 0x9f, 0xe8, 0x08, 0x00, 0x2b, 0x10, 0x48, 0x60};

inline void head(Bytes& b, uint8_t type, uint32_t call) {
    b = {5, 0, type, kFirst | kLast, 0x10, 0, 0, 0};   // version 5.0, little-endian, ASCII, IEEE
    put16(b, 0);                                       // (frag_length, below)
    put16(b, 0);
    put32(b, call);
}
inline void finish(Bytes& b) { set16(b, 8, static_cast<uint16_t>(b.size())); }

inline Bytes bind(uint32_t call = 1) {
    Bytes b;
    head(b, kBind, call);
    put16(b, kMaxFrag);
    put16(b, kMaxFrag);
    put32(b, 0);              // a new association group
    b.push_back(1);           // one context
    b.insert(b.end(), 3, 0);
    put16(b, 0);              // its id
    b.push_back(1);           // one transfer syntax
    b.push_back(0);
    b.insert(b.end(), kSrvsvc, kSrvsvc + 16);
    put16(b, 3); put16(b, 0);
    b.insert(b.end(), kNdr, kNdr + 16);
    put32(b, 2);
    finish(b);
    return b;
}

// The bind accepted: a bind_ack whose one result is 0 (acceptance).
inline bool bound(const uint8_t* p, size_t n) {
    if (n < 26 || p[0] != 5 || p[2] != kBindAck || get16(p + 8) > n) return false;
    const uint16_t sec_len = get16(p + 24);
    size_t at = 26 + sec_len;
    at = (at + 3) & ~size_t{3};
    if (at + 4 + 2 > n) return false;
    const uint8_t results = p[at];
    return results >= 1 && get16(p + at + 4) == 0;
}

// An NDR string: a unique pointer to a conformant varying UTF-16 string, NUL included.
inline void string(Bytes& b, std::string_view s, uint32_t referent) {
    Bytes u = utf16le(s);
    u.push_back(0); u.push_back(0);
    const uint32_t chars = static_cast<uint32_t>(u.size() / 2);
    put32(b, referent);
    put32(b, chars); put32(b, 0); put32(b, chars);
    b.insert(b.end(), u.begin(), u.end());
    while (b.size() % 4) b.push_back(0);
}

inline Bytes enumRequest(std::string_view server, uint32_t call = 2) {
    Bytes stub;
    string(stub, std::string("\\\\") + std::string(server), 0x00020000);
    put32(stub, 1);            // InfoStruct.Level
    put32(stub, 1);            // the union's switch
    put32(stub, 0x00020004);   // → SHARE_INFO_1_CONTAINER
    put32(stub, 0);            //   EntriesRead
    put32(stub, 0);            //   Buffer: null
    put32(stub, 0xFFFFFFFF);   // PreferedMaximumLength: all
    put32(stub, 0x00020008);   // → ResumeHandle
    put32(stub, 0);
    Bytes b;
    head(b, kRequest, call);
    put32(b, static_cast<uint32_t>(stub.size()));   // alloc_hint
    put16(b, 0);                                     // context id
    put16(b, 15);                                    // opnum: NetShareEnumAll
    b.insert(b.end(), stub.begin(), stub.end());
    finish(b);
    return b;
}

// Answers in pieces (each PDU a fragment; the last says so), their stubs joined.
struct Pdus {
    Bytes buffer, stub;
    bool last = false, broken = false;
    uint32_t fault = 0;
    void add(const uint8_t* p, size_t n) {
        buffer.insert(buffer.end(), p, p + n);
        while (!last && !broken && buffer.size() >= 16) {
            const uint16_t len = get16(&buffer[8]);
            if (buffer[0] != 5 || len < 24) { broken = true; return; }
            if (buffer.size() < len) return;
            if (buffer[2] == kFault) { fault = get32(&buffer[24]); broken = true; return; }
            if (buffer[2] != kResponse) { broken = true; return; }
            const uint16_t auth = get16(&buffer[10]);
            const size_t end = len - (auth ? auth + 8u : 0u);
            if (end < 24) { broken = true; return; }
            stub.insert(stub.end(), buffer.begin() + 24, buffer.begin() + end);
            last = buffer[3] & kLast;
            buffer.erase(buffer.begin(), buffer.begin() + len);
            if (stub.size() > (4u << 20)) { broken = true; return; }
        }
    }
    bool done() const { return last || broken; }
};

namespace detail {
struct Reader {
    const Bytes& b;
    size_t at = 0;
    bool bad = false;
    uint32_t u32() {
        at = (at + 3) & ~size_t{3};
        if (at + 4 > b.size()) { bad = true; return 0; }
        const uint32_t v = get32(&b[at]);
        at += 4;
        return v;
    }
    std::string str() {
        const uint32_t max = u32(), off = u32(), actual = u32();
        if (bad || off != 0 || actual > max || actual > 10000 || at + actual * 2 > b.size()) { bad = true; return {}; }
        std::string s = utf8(b.data() + at, actual * 2);
        at += actual * 2;
        while (!s.empty() && s.back() == '\0') s.pop_back();
        return s;
    }
};
}  // namespace detail

enum : uint32_t { kDiskTree = 0, kSpecial = 0x80000000, kTemporary = 0x40000000 };

// The disk shares a person would open; nothing if the stub can't be read or the call failed.
inline std::optional<std::vector<std::string>> shareNames(const Bytes& stub) {
    detail::Reader r{stub};
    if (r.u32() != 1 || r.u32() != 1) return std::nullopt;   // level 1, switch 1
    if (r.u32() == 0) return std::nullopt;                    // the container's pointer
    const uint32_t count = r.u32();
    const uint32_t array = r.u32();
    if (r.bad || count > 100000) return std::nullopt;
    struct One { uint32_t name_ptr, type, remark_ptr; };
    std::vector<One> ones;
    if (array) {
        if (r.u32() != count) return std::nullopt;            // the array's conformance
        for (uint32_t i = 0; i < count && !r.bad; ++i) ones.push_back({r.u32(), r.u32(), r.u32()});
    }
    std::vector<std::string> out;
    for (const One& o : ones) {
        const std::string name = o.name_ptr ? r.str() : "";
        if (o.remark_ptr) (void)r.str();
        if (r.bad) return std::nullopt;
        const uint32_t kind = o.type & ~(kSpecial | kTemporary);
        if (kind == kDiskTree && !(o.type & kSpecial) && !name.empty() && name.back() != '$') out.push_back(name);
    }
    (void)r.u32();                                             // TotalEntries
    if (r.u32()) (void)r.u32();                                // ResumeHandle
    const uint32_t result = r.u32();
    if (r.bad || result != 0) return std::nullopt;
    return out;
}

}  // namespace fbx::xserver::smb::rpc

namespace fbx::xserver::smb {

constexpr uint32_t kPipeTransceive = 0x0011C017;
enum : uint32_t { kIsFsctl = 1 };

inline Bytes ioctl(const FileId& f, uint32_t code, const Bytes& input, uint32_t max_out = 65536) {
    using namespace wire;
    Bytes b;
    put16(b, 57);
    put16(b, 0);
    put32(b, code);
    put64(b, f.persistent);
    put64(b, f.volatile_);
    put32(b, kHeader + 56);
    put32(b, static_cast<uint32_t>(input.size()));
    put32(b, 0);
    put32(b, 0);
    put32(b, 0);
    put32(b, max_out);
    put32(b, kIsFsctl);
    put32(b, 0);
    b.insert(b.end(), input.begin(), input.end());
    return b;
}

// The output; STATUS_BUFFER_OVERFLOW (more to read from the pipe) is fine too.
inline std::optional<Bytes> ioctlAnswer(const uint8_t* p, size_t n) {
    std::optional<Header> h;
    const uint8_t* r = detail::body(p, n, kIoctl, 49, h, {kStatusOk, kStatusBufferOverflow});
    if (!r || n < kHeader + 48) return std::nullopt;
    const uint32_t at = wire::get32(r + 32), len = wire::get32(r + 36);
    if (!len) return Bytes{};
    if (!detail::inside(at, len, n)) return std::nullopt;
    return Bytes(p + at, p + at + len);
}

}  // namespace fbx::xserver::smb
