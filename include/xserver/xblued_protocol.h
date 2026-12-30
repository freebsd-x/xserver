#pragma once

// xblued wire protocol: the compositor (uid 1001) ↔ xblued (root).
//
// Same framing as xsessiond: AF_UNIX SOCK_SEQPACKET, one message per datagram,
// every send with MSG_EOR (FreeBSD coalesces SEQPACKET sends without it). A
// message is a fixed header followed by `len` payload bytes. Replies echo the
// request's serial; pushes (unsolicited events) carry serial 0. All integers
// are host byte order — local only.

#include <cstdint>

namespace fbx::xserver::xblued {

inline constexpr uint32_t kMagic      = 0x58424C31u;   // "XBL1"
inline constexpr uint16_t kVersion    = 1;
inline constexpr uint32_t kMaxMessage = 4096;
inline constexpr const char* kDefaultSocketPath = "/var/run/xblued.sock";
inline constexpr const char* kSocketPathEnv     = "XBLUED_SOCK";
inline constexpr uint32_t kPushSerial = 0;

enum class Opcode : uint16_t {
    Hello          = 1,   //                       → Welcome (result = caps)
    GetState       = 2,   //                       → State (payload AdapterInfo)
    SetPowered     = 3,   // payload uint8 on/off  → Result
    StartDiscovery = 4,   //                       → Result (results come as pushes)
    StopDiscovery  = 5,   //                       → Result
    ListDevices    = 6,   //                       → Devices (payload DeviceInfo[result])
    Forget         = 7,   // payload uint8[6] addr → Result
    Pair           = 8,   // payload uint8[6] addr → Result (started; PairingDone ends it)
    Disconnect     = 9,   // payload uint8[6] addr → Result
    Connect        = 10,  // payload uint8[6] addr → Result (as Pair, keeping a key it has)
};

enum class Reply : uint16_t {
    Welcome   = 1,
    State     = 2,
    Result    = 3,        // result = 0 or a negative errno
    Devices   = 4,        // result = count
    // Pushes (serial 0).
    AdapterChanged = 0x81,   // payload AdapterInfo
    DeviceFound    = 0x82,   // payload DeviceInfo (new device, or a name/RSSI update)
    DiscoveryDone  = 0x83,   // no payload
    DeviceChanged  = 0x84,   // payload DeviceInfo (paired / connected changed)
    PairingDone    = 0x85,   // payload uint8[6] addr; result = 0 or a negative errno
    PairingCode    = 0x86,   // payload CodeInfo: to be typed on the device being paired
    Error     = 0xFFFF,      // result = negative errno
};

inline constexpr int32_t kCapDiscovery = 1 << 0;
inline constexpr int32_t kCapPairing   = 1 << 1;   // Pair / Connect / Disconnect, DeviceChanged / PairingDone

struct Header {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;        // Opcode (request) or Reply
    uint32_t serial;
    int32_t  result;      // replies; 0 in requests
    uint32_t len;         // payload bytes that follow
};

struct AdapterInfo {
    uint8_t present;      // an adapter (ubtN) is open
    uint8_t powered;      // scans on, usable
    uint8_t discovering;
    uint8_t reserved;
    uint8_t addr[6];      // wire order (LSB first)
    char    name[64];     // the adapter's node, e.g. "ubt0hci"
};

inline constexpr uint8_t kDevPaired    = 1 << 0;
inline constexpr uint8_t kDevConnected = 1 << 1;
inline constexpr uint8_t kDevInRange   = 1 << 2;   // seen in the current/last discovery
inline constexpr uint8_t kDevHasRssi   = 1 << 3;

struct DeviceInfo {
    uint8_t  addr[6];     // wire order (LSB first)
    uint8_t  flags;       // kDev*
    int8_t   rssi;        // dBm, valid with kDevHasRssi
    uint32_t cod;         // class of device
    char     name[64];    // UTF-8, NUL terminated ("" if not known yet)
};

struct CodeInfo {
    uint8_t addr[6];
    char    code[10];     // digits, NUL terminated
};

static_assert(sizeof(Header) == 20);
static_assert(sizeof(CodeInfo) == 16);
static_assert(sizeof(AdapterInfo) == 74);
static_assert(sizeof(DeviceInfo) == 76);
inline constexpr uint32_t kMaxDevicesPerReply = (kMaxMessage - sizeof(Header)) / sizeof(DeviceInfo);

}  // namespace fbx::xserver::xblued
