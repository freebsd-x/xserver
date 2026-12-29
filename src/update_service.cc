#include "xserver/aside.h"
#include "xserver/update_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/async_shell.h"
#include "xserver/pkg_parse.h"
#include <iostream>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <span>
#include <thread>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

// Cached count of outdated packages. The `pkg` query below can block for a long
// time (repo lock, slow/absent network), so it must NEVER run on the
// compositor's single event-loop thread — doing so froze the whole desktop
// (input, XBus, presentation) whenever a client asked for the update count. It
// is refreshed on a detached background thread; handlers read this cache.
static std::atomic<uint32_t> g_pending_updates{0};
static std::atomic<bool>     g_update_check_inflight{false};
// Whether pkg has been asked yet: until then the cached 0 isn't "up to date", so it
// isn't announced (the shell forgets which updates it told of when it hears 0).
static std::atomic<bool>     g_checked{false};

static std::atomic<bool> g_without_pkg{false};

void UpdateService::withoutPkg() noexcept { g_without_pkg = true; }

// What's out of date, and its lines for UpdateAvailableState::names_ (guarded).
static std::mutex  g_names_mutex;
static std::string g_pending_names;

static std::string pendingNames() noexcept {
    std::lock_guard<std::mutex> lk(g_names_mutex);
    return g_pending_names;
}

static shared::UpdateAvailableState stateOf(uint32_t count, const std::string& names) noexcept {
    shared::UpdateAvailableState st{};
    st.count_ = count;
    std::memcpy(st.names_, names.data(), std::min(names.size(), sizeof(st.names_) - 1));
    return st;
}

// What pkg::kOutdated says: a line per outdated package, with the version it can go to.
// Nothing when pkg didn't finish (none here, or cut off): what it had said by then is no
// count. Blocking — background only.
static std::optional<std::vector<pkg::Upgrade>> queryPendingUpdatesBlocking() noexcept {
    if (g_without_pkg) {
        // Headless: what pkg would have said, if the test says; else N made up.
        if (const char* said = std::getenv("FBX_PKG_VERSION_OUTPUT")) return pkg::others(pkg::parseOutdated(said));
        const char* n = std::getenv("FBX_PKG_UPDATES");
        std::vector<pkg::Upgrade> made(n ? std::strtoul(n, nullptr, 10) : 0);
        for (size_t i = 0; i < made.size(); ++i) made[i] = {"pkg" + std::to_string(i + 1), "1.0", "1.1"};
        return made;
    }
    // posix_spawn, not popen (see async_shell.h — popen deadlocks the forked child on
    // a libc stdio lock in the multithreaded compositor).
    int code = -1;
    const std::string said = spawnArgvCapture({pkg::kOutdated.begin(), pkg::kOutdated.end()}, {.timeout_sec = 120, .exit_code = &code});
    if (code != 0) return std::nullopt;
    return pkg::others(pkg::parseOutdated(said));
}

static void broadcastAvailable(uint32_t count) noexcept;

// Kick a background refresh of the cached count if one isn't already running.
// Returns immediately; the compositor never blocks on pkg. When the count it finds
// is new, everyone is told: the asker got the cached count, so the shell's first
// question at login got 0 and its badge waited for the next, an hour later.
// (Broadcasting from this thread is safe: the client list and each send are locked.)
static void refreshPendingUpdatesAsync() noexcept {
    bool expected = false;
    if (!g_update_check_inflight.compare_exchange_strong(expected, true)) return;
    aside([] {
        const auto found = queryPendingUpdatesBlocking();
        if (!found) {   // (what's known stays, until it's asked again)
            std::cerr << "[UpdateService] pkg didn't say what's out of date.\n";
            g_update_check_inflight.store(false, std::memory_order_relaxed);
            return;
        }
        const auto& ups = *found;
        const auto count = static_cast<uint32_t>(ups.size());
        std::string names = pkg::describe(ups, sizeof(shared::UpdateAvailableState::names_) - 1);
        bool changed;
        {
            std::lock_guard<std::mutex> lk(g_names_mutex);
            changed = names != g_pending_names;
            g_pending_names = names;
        }
        const uint32_t before = g_pending_updates.exchange(count, std::memory_order_relaxed);
        if (!g_checked.exchange(true) || count != before || changed) broadcastAvailable(count);
        g_update_check_inflight.store(false, std::memory_order_relaxed);
    });
}

static void broadcastAvailable(uint32_t count) noexcept {
    shared::XBusMessage bcast{};
    bcast.magic_ = shared::XBUS_MAGIC;
    std::strncpy(bcast.service_name_, "com.freebsdx.Update",
                 sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::UpdateOpcode::UpdatesAvailable);
    const auto st = stateOf(count, pendingNames());
    std::memcpy(bcast.payload_, &st, sizeof(st));
    BroadcastXBusMessage(bcast);
}

bool UpdateService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                   const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Update") != 0) return false;

    using Op = shared::UpdateOpcode;
    shared::XBusMessage response = msg;

    switch (static_cast<Op>(msg.opcode_)) {

    case Op::CheckForUpdates: {
        // Reply with the cached count immediately and kick a background refresh —
        // never block the event loop on pkg. (The refresh starts after the reply and its
        // broadcast are sent, so what it finds is always told last: started first, a quick
        // check could announce the new count before these and be undone by the old one.)
        uint32_t count = g_pending_updates.load(std::memory_order_relaxed);
        std::cout << "[UpdateService] " << count << " package(s) with updates available (cached).\n";
        const auto st = stateOf(count, pendingNames());
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        // Also broadcast so all connected clients learn about pending updates
        // (once there's been a check: the 0 cached before it means "don't know yet").
        if (g_checked.load()) broadcastAvailable(count);
        refreshPendingUpdatesAsync();
        break;
    }

    default:
        std::cerr << "[UpdateService] Unknown opcode " << msg.opcode_ << "\n";
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    return true;
}

} // namespace fbx::xserver
