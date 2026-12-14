// libFuzzer harness for the XBus dispatcher (review #6): what any app can send
// the compositor. Each input becomes one message, as it arrives on an app's
// socket, handed to XBusDispatcher::ProcessMessage from an untrusted,
// sandboxed client.
//
// Input layout: byte 0 picks the form.
//   bit 7 clear: a well-formed message. Byte 1 picks the service from the list
//                apps may call (xbus_policy::kAppServices); the opcode is byte 2,
//                or bytes 2-5 when bit 6 is set; the rest is the payload.
//   bit 7 set:   bytes 1.. are sent as they are (framing, magic, names).
//
// The harness enters Capsicum capability mode before the first input, so no
// service it reaches can act outside this process: no programs run, no files
// open by path, no sockets connect. It is also exactly what a real app is.
// Inside capability mode libFuzzer can't write its crash files, so each input
// is first written to FBX_FUZZ_LAST (default ./xbus-fuzz-last-input), opened
// beforehand: after a crash it holds the input that caused it. Symbols can't
// be looked up in the sandbox either: replay that input with
// FBX_FUZZ_NO_SANDBOX=1 for a readable stack (it then really runs what the
// services do, so only replay, never fuzz, that way). See README.md.

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/xbus_policy.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <memory>
#include <sanitizer/common_interface_defs.h>
#include <span>
#include <string>
#include <sys/capsicum.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace fbx;
using namespace fbx::xserver;

namespace {

int g_last = -1;                         // where each input is saved first
std::shared_ptr<IpcSocket> g_client;     // the "app": the dispatcher's end
int g_app = -1;                          // the app's own end, drained of replies

void setUp() {
    const char* last = std::getenv("FBX_FUZZ_LAST");
    g_last = ::open(last && *last ? last : "xbus-fuzz-last-input", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);

    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) std::abort();
    // Big buffers: a reply is never lost for want of room before it's drained.
    const int big = 1 << 20;
    for (int fd : sv) {
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    }
    (void)::fcntl(sv[0], F_SETFL, O_NONBLOCK);
    g_client = std::make_shared<IpcSocket>(UniqueFd(sv[0]));
    g_app = sv[1];

    const char* no = std::getenv("FBX_FUZZ_NO_SANDBOX");
    if (no && std::strcmp(no, "1") == 0) return;

    // Services that fork can't exec in capability mode; keep a runaway from
    // filling the process table anyway.
    rlimit nproc{64, 64};
    (void)::setrlimit(RLIMIT_NPROC, &nproc);

    // The sanitizers read the process's memory map to report; capability mode
    // refuses that, and a report then deadlocked. Let them cache it now.
    __sanitizer_sandbox_arguments args{};
    args.coverage_fd = -1;
    __sanitizer_sandbox_on_notify(&args);

    if (::cap_enter() != 0) {
        std::perror("cap_enter");
        std::abort();
    }
}

// One wire message from the input (see the layout above).
std::vector<uint8_t> message(const uint8_t* data, size_t size) {
    if (data[0] & 0x80) return {data + 1, data + size};
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    m.transaction_id_ = 1;
    const auto& names = xbus_policy::kAppServices;
    const std::string name = "com.freebsdx." + std::string(names[data[1] % std::size(names)]);
    std::memcpy(m.service_name_, name.data(), std::min(name.size(), sizeof(m.service_name_) - 1));
    size_t at = 2;
    if (data[0] & 0x40) {
        uint32_t op = 0;
        const size_t n = std::min<size_t>(4, size - at);
        std::memcpy(&op, data + at, n);
        m.opcode_ = op;
        at += n;
    } else {
        m.opcode_ = at < size ? data[at++] : 0;
    }
    if (at < size) std::memcpy(m.payload_, data + at, std::min(size - at, sizeof(m.payload_)));
    const auto* p = reinterpret_cast<const uint8_t*>(&m);
    return {p, p + sizeof(m)};
}

}  // namespace

// What main.cc provides the dispatcher, for a client with no windows: it owns
// no surface, and keyboard grabs (the shell's) have nothing to grab.
namespace fbx::xserver {
bool clientOwnsSurface(const IpcSocket*, uint32_t) noexcept { return false; }
void shellKeyboardGrab(bool) noexcept {}
}  // namespace fbx::xserver

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) return 0;
    if (!g_client) setUp();
    if (g_last >= 0) {
        (void)::ftruncate(g_last, 0);
        (void)::pwrite(g_last, data, size, 0);
    }
    const std::vector<uint8_t> msg = message(data, size);
    UniqueFd fd_opt;
    (void)XBusDispatcher::ProcessMessage(g_client, std::span<const uint8_t>(msg.data(), msg.size()), fd_opt);
    char drain[4096];
    while (::recv(g_app, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
    return 0;
}
