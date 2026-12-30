#pragma once

// xsessiond wire protocol (phase 1: authentication only).
//
// One request = one AF_UNIX SOCK_SEQPACKET datagram; one reply = one datagram.
// SEQPACKET preserves message boundaries — but ONLY if the sender delimits each
// record with MSG_EOR. On FreeBSD, sends without MSG_EOR coalesce into one
// recvmsg and the boundary guarantee is lost (the same trap that bit the XBus
// transport). Every send here therefore passes MSG_NOSIGNAL | MSG_EOR, and each
// message stays ≤ kMaxMessage so a record never spans reads. Every datagram
// begins with a fixed header; variable-length fields (username, secret) follow
// the request header in order. All integers are host byte order — local-only.
//
// Kept deliberately tiny and dependency-free so both the standalone privileged
// daemon (xsessiond.cc) and the unprivileged compositor client (xsessiond_client.cc)
// can share it. Device brokering / session opcodes (phases 2–3) will extend the
// Opcode/Reply enums; the header layout is versioned so old clients fail closed.

#include <cstdint>

namespace fbx::xserver::xsessiond {

inline constexpr uint32_t kMagic       = 0x46534431u; // "FSD1"
inline constexpr uint16_t kVersion     = 1;
inline constexpr uint32_t kMaxMessage  = 4096;        // hard cap per datagram
inline constexpr uint32_t kMaxField    = 1024;        // per variable-length field
inline constexpr const char* kDefaultSocketPath = "/var/run/xsessiond.sock";
// Override for tests / running the daemon unprivileged in a scratch dir.
inline constexpr const char* kSocketPathEnv = "XSESSIOND_SOCK";

enum class Opcode : uint16_t {
    Hello        = 1,   // no fields                  → Welcome
    Authenticate = 2,   // field1=user, field2=secret → AuthResult
    // Session lifecycle. A connection carries one session: Authenticate must
    // succeed first (it sets the connection's authenticated user), then
    // StartSession opens the PAM session + utmpx login record. The session ends
    // when the client sends EndSession *or* simply closes the connection — so a
    // crashed compositor is still logged out. field1 = 4-byte session-leader pid
    // (host order), recorded in utmpx.
    StartSession = 3,   // field1=leader_pid          → SessionResult
    EndSession   = 4,   // no fields                  → SessionResult
    // Device brokering (phase 2a). The root daemon open()s an allowlisted seat
    // device node (DRM/evdev) and hands the fd to the unprivileged compositor
    // over SCM_RIGHTS, so the compositor never opens a privileged node itself.
    // Devices are leased per connection: they are closed on CloseDevice or when
    // the connection drops. field1 = device path (OpenDevice) or 4-byte device
    // id (CloseDevice), host order.
    OpenDevice   = 5,   // field1=path                → Device (+ fd via SCM_RIGHTS)
    CloseDevice  = 6,   // field1=device_id           → DeviceClosed
    // Seat activation. xsessiond tells the seat's owner about VT switches with
    // unsolicited SeatDisable/SeatEnable push replies (below). On SeatDisable the
    // compositor must quiesce the GPU (stop page-flipping) and answer
    // DisableAck; only then does the daemon drop DRM master and let the switch
    // happen. No fields; the connection holds exactly one seat so no id is needed.
    DisableAck   = 7,   // no fields                  → (no reply; unblocks daemon)
    // Privilege broker (phase 3). The unprivileged compositor asks the root
    // daemon to perform an allowlisted privileged operation (see priv_ops.h):
    // field1 = verb, field2 = argument. The daemon validates via
    // privops::validateOp and performs ONLY known verbs with safe args — never
    // an arbitrary command. → PrivilegedResult.
    RunPrivilegedOp = 8, // field1=verb, field2=arg    → PrivilegedResult
    // Native seat (VT) control — xsessiond's own seatd role, no seatd needed.
    // TakeSeat: the compositor claims the active VT. The daemon switches it to
    // process-controlled switching (VT_PROCESS), graphics mode and raw keyboard,
    // then relays VT switches as SeatDisable/SeatEnable pushes, drops/regains
    // DRM master and revokes input around them, and restores the text console
    // when this connection closes (even on a crash). One owner at a time.
    // → SeatResult: 1 = VT taken, negative errno on failure (-EBUSY: another
    // connection owns the seat; -EIO: the VT couldn't be claimed). A daemon
    // older than this answers Error(-ENOSYS).
    TakeSeat     = 9,   // no fields                  → SeatResult
    // SwitchVt: switch to VT n (1-based; Ctrl+Alt+Fn). In K_CODE mode the
    // kernel doesn't act on those keys itself, so the compositor asks. Only the
    // seat owner may. field1 = 4-byte n (host order). → SeatResult 0 / -errno.
    SwitchVt     = 10,  // field1=vt number           → SeatResult
    // LaunchSession: the sign-in screen (run by xsessiond as xgreeter, §17 of
    // the design) hands over to the person whose password was right on this
    // connection: xsessiond takes their PAM session and starts their desktop,
    // as them, once the sign-in screen has ended. Only from the xgreeter
    // account, only with xsessiond_desktop on. No fields. → SessionResult 1,
    // or -errno (-ENOSYS off, -EPERM not the sign-in screen, -EACCES no right
    // password first, -EBUSY not signing in now).
    LaunchSession = 11, // no fields                  → SessionResult
    // HoldScreen: the seat's owner is about to end and another compositor will
    // follow (the sign-in screen handing over, or a desktop signed out of): keep
    // the VT and what is on the screen until it takes the seat, instead of the
    // text console in between. Only with xsessiond_desktop on, only from the
    // owner, with its VT in front. If nobody follows in kHoldMs the console
    // comes back. field1 = the console's own screen (console_screen.h), passed
    // to the next one. → SeatResult 1 (the owner then leaves the display as it
    // is), or -errno (it puts the console back, as without this).
    HoldScreen   = 12,  // field1=console screen      → SeatResult
    // ShowSignIn: "Switch user" from the desktop in front (on its seat
    // connection; it has locked itself): it goes behind, still running, and
    // the sign-in screen comes in front. Only with xsessiond_desktop on.
    // → SeatResult 1, or -errno (-ENOSYS off, -EPERM not the desktop in front,
    // -EAGAIN not now).
    ShowSignIn   = 13,  // no fields                  → SeatResult
    // SwitchTo: from the sign-in screen, after a right password on this
    // connection for someone whose desktop is behind: the sign-in screen ends
    // (HoldScreen) and that desktop comes in front, still locked. Like
    // LaunchSession, it names no one. → SessionResult 1, or -errno (-ENOSYS,
    // -EPERM not the sign-in screen, -EACCES no right password, -ESRCH no
    // desktop of theirs: LaunchSession).
    SwitchTo     = 14,  // no fields                  → SessionResult
    // Sessions: who is signed in (each with a desktop open), for the sign-in
    // screen to mark them. Only from the sign-in screen. → Sessions: result =
    // how many bytes follow the header, the logins one a line; or Error.
    Sessions     = 15,  // no fields                  → Sessions
    // Others: how many other people have a desktop open, for a desktop to warn
    // before shutting down. Only from a desktop. → SeatResult: the count, or -EPERM.
    Others       = 16,
    // A PIN in place of the password (pin.h): field1=user, field2=PIN, or none to ask whether
    // one may be tried now. Like Authenticate, it sets the connection's user when right.
    AuthenticatePin = 17, // field1=user, field2=PIN  → AuthResult (pin::answer's numbers)
};

enum class Reply : uint16_t {
    Welcome       = 1,  // result = capability bitmask
    AuthResult    = 2,  // result = 1 accept, 0 reject
    SessionResult = 3,  // result = 1 ok, 0 failed
    // Device reply: result >= 0 is the device id and an fd rides in the
    // ancillary SCM_RIGHTS buffer; result < 0 is a negative errno and no fd.
    Device        = 4,  // result = device id (>=0) + fd, or negative errno
    DeviceClosed  = 5,  // result = 1 closed, 0 unknown id
    // Unsolicited seat-activation push events. Sent by the daemon on a
    // VT switch, not in response to any request, with serial = 0. SeatDisable:
    // the seat is being taken away — the compositor must stop touching the GPU
    // and reply DisableAck. SeatEnable: the seat is back — reacquire + repaint.
    SeatDisable   = 6,  // serial = 0, result = 0 (push)
    SeatEnable    = 7,  // serial = 0, result = 0 (push)
    // Privilege broker: result = 0 on success, or a negative errno-ish code.
    PrivilegedResult = 8,
    // Sessions reply: result = the bytes of logins (one a line) after the header.
    Sessions      = 10,
    // Push, after SeatEnable: this desktop came back in front because its
    // owner signed in again at the sign-in screen (their password was checked
    // there), so it may unlock. serial = 0, result = 0.
    SeatFront     = 11,
    // TakeSeat / SwitchVt / HoldScreen reply — see those opcodes.
    SeatResult    = 9,
    Error         = 0xFFFF, // result = negative errno-ish code
};

// serial value stamped on unsolicited push replies (SeatDisable/SeatEnable),
// which do not correspond to any client request.
inline constexpr uint32_t kPushSerial = 0;

// Capability bits reported in Welcome.result.
inline constexpr int32_t kCapAuthenticate = 1 << 0;
inline constexpr int32_t kCapSession      = 1 << 1;
inline constexpr int32_t kCapDevice       = 1 << 2;
inline constexpr int32_t kCapActivation   = 1 << 3;  // relays SeatDisable/Enable
inline constexpr int32_t kCapPrivileged   = 1 << 4;  // runs allowlisted root ops
inline constexpr int32_t kCapVt           = 1 << 5;  // TakeSeat / SwitchVt (native VT)

// Request datagram: RequestHeader, then field1_len bytes, then field2_len bytes.
struct RequestHeader {
    uint32_t magic;       // kMagic
    uint16_t version;     // kVersion
    uint16_t opcode;      // Opcode
    uint32_t serial;      // echoed back in the reply
    uint32_t field1_len;  // e.g. username length
    uint32_t field2_len;  // e.g. secret length
};

// Reply datagram: exactly this header (no trailing bytes in phase 1).
struct ReplyHeader {
    uint32_t magic;       // kMagic
    uint16_t version;     // kVersion
    uint16_t reply;       // Reply
    uint32_t serial;      // echoes the request serial
    int32_t  result;      // see per-Reply meaning above
};

} // namespace fbx::xserver::xsessiond
