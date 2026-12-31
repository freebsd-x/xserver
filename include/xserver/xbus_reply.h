#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/words.h"
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <mutex>
#include <vector>

// Framing helpers shared by XBus service handlers: framed replies that echo
// transaction_id_, empty acks, broadcasts, and paged lists.
namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace svc {

template <typename T>
void reply(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client,
           const char* service, uint32_t opcode, const T* payload) {
    shared::XBusMessage r{};
    r.transaction_id_ = msg.transaction_id_;
    std::strncpy(r.service_name_, service, sizeof(r.service_name_) - 1);
    r.opcode_ = opcode;
    if (payload) {
        static_assert(sizeof(T) <= sizeof(r.payload_));
        std::memcpy(r.payload_, payload, sizeof(T));
    }
    client->sendMessage({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
}

// Any thread. Sending never waits: to a program that's slow to read there may be no room
// just now, so it's tried for up to `tries` × 20 ms (on the event loop: once).
template <typename T>
void sendReply(const std::shared_ptr<IpcSocket>& to, const shared::XBusMessage& request, const T& payload, int fd = -1, int tries = 1) noexcept {
    static_assert(sizeof(T) <= sizeof(shared::XBusMessage::payload_));
    shared::XBusMessage m{};
    m.transaction_id_ = request.transaction_id_;
    m.opcode_ = request.opcode_;
    std::memcpy(m.service_name_, request.service_name_, sizeof(m.service_name_));
    std::memcpy(m.payload_, &payload, sizeof(payload));
    for (;;) {
        const auto sent = to->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd);
        if (sent || --tries <= 0 || (sent.error().value() != EAGAIN && sent.error().value() != EWOULDBLOCK && sent.error().value() != ENOBUFS)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

inline void ack(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client,
                const char* service) {
    reply<char>(msg, client, service, msg.opcode_, nullptr);
}

template <typename T>
void broadcast(const char* service, uint32_t opcode, const T* payload) {
    shared::XBusMessage b{};
    std::strncpy(b.service_name_, service, sizeof(b.service_name_) - 1);
    b.opcode_ = opcode;
    if (payload) {
        static_assert(sizeof(T) <= sizeof(b.payload_));
        std::memcpy(b.payload_, payload, sizeof(T));
    }
    BroadcastXBusMessage(b);
}

// Page size comes from the contract's entries_ array (3 for most, 2 for
// PrintJobPage).
template <typename Page, typename Item, typename Fill>
Page makePage(uint32_t page, const std::vector<Item>& items, Fill fill) {
    constexpr uint32_t kPer = std::extent_v<decltype(Page::entries_)>;
    Page pg{};
    pg.page_  = page;
    pg.total_ = static_cast<uint32_t>(items.size());
    uint64_t start = static_cast<uint64_t>(page) * kPer;
    uint32_t n = 0;
    for (; n < kPer && start + n < items.size(); ++n) fill(pg.entries_[n], items[start + n]);
    pg.count_    = n;
    pg.has_more_ = (start + n < items.size()) ? 1u : 0u;
    return pg;
}

// Puts up a notice, from any thread: for something asked for that couldn't be done. It's
// said by NotificationService::sayTold, within a second. `kept`: it goes in the list too, and
// clicked there it opens `opens` ("com.freebsdx.settings") on `what` ("mobile"), if given.
struct Told {
    std::string app;
    Words title, why;
    uint32_t timeout_ms = 6000;
    bool kept = false;
    std::string opens, what;
};
inline std::mutex g_told_mu;
inline std::vector<Told> g_told;
inline void tell(Told t) {
    std::lock_guard lk(g_told_mu);
    g_told.push_back(std::move(t));
}
inline void tellUser(const char* app, Words title, Words why) { tell({app, std::move(title), std::move(why)}); }

inline uint32_t readPage(const shared::XBusMessage& msg) {
    uint32_t page = 0;
    std::memcpy(&page, msg.payload_, sizeof(page));
    return page;
}

}  // namespace svc
}  // namespace fbx::xserver
