#include "xserver/keychain_service.h"
#include "xserver/keychain_store.h"
#include "shared/logger.h"
#include <cstring>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

void KeychainService::init() noexcept {
    LOG_INFO("KeychainService: ready (com.freebsdx.Keychain)");
}

// ─── IPC reply helpers ────────────────────────────────────────────────────────
void KeychainService::sendStatus(IpcSocket* client, uint32_t tid,
                                  bool success,
                                  uint32_t item_count) noexcept {
    shared::KeychainStatusResponse resp{};
    resp.success_    = success ? 1u : 0u;
    resp.item_count_ = item_count;

    shared::XBusMessage reply{};
    reply.transaction_id_ = tid;
    std::strncpy(reply.service_name_, "com.freebsdx.Keychain",
                 sizeof(reply.service_name_) - 1);
    std::memcpy(reply.payload_, &resp, sizeof(resp));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
}

void KeychainService::sendItem(IpcSocket* client, uint32_t tid, bool found,
                                const std::string& service,
                                const std::string& account,
                                const std::string& secret) noexcept {
    shared::KeychainItemResponse resp{};
    resp.found_ = found ? 1u : 0u;
    std::strncpy(resp.service_, service.c_str(), sizeof(resp.service_) - 1);
    std::strncpy(resp.account_, account.c_str(), sizeof(resp.account_) - 1);
    std::strncpy(resp.secret_,  secret.c_str(),  sizeof(resp.secret_)  - 1);

    shared::XBusMessage reply{};
    reply.transaction_id_ = tid;
    std::strncpy(reply.service_name_, "com.freebsdx.Keychain",
                 sizeof(reply.service_name_) - 1);
    std::memcpy(reply.payload_, &resp, sizeof(resp));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
}

void KeychainService::broadcastChanged() noexcept {
    shared::XBusMessage bcast{};
    std::strncpy(bcast.service_name_, "com.freebsdx.Keychain",
                 sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::KeychainOpcode::Changed);
    BroadcastXBusMessage(bcast);
}

// ─── Message handler ──────────────────────────────────────────────────────────
void KeychainService::handleMessage(const shared::XBusMessage& msg,
                                     std::shared_ptr<IpcSocket> client) noexcept {
    try {
        handle(msg, client);
    } catch (...) {}
}

void KeychainService::handle(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client) {
    using O = shared::KeychainOpcode;
    const uint32_t tid = msg.transaction_id_;
    auto count = [] { return static_cast<uint32_t>(keychain::names().size()); };
    auto lookup = [&] {
        shared::KeychainLookupRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r.service_[sizeof(r.service_) - 1] = r.account_[sizeof(r.account_) - 1] = '\0';
        return std::pair<std::string, std::string>(r.service_, r.account_);
    };

    switch (static_cast<O>(msg.opcode_)) {
    case O::Unlock: {
        shared::KeychainUnlockRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r.master_password_[sizeof(r.master_password_) - 1] = '\0';
        const bool ok = keychain::unlock(r.master_password_);
        ::explicit_bzero(&r, sizeof(r));
        LOG_INFO("KeychainService: {}", ok ? "unlocked" : "not unlocked");
        sendStatus(client.get(), tid, ok, ok ? count() : 0);
        break;
    }
    case O::Lock:
        keychain::lock();
        LOG_INFO("KeychainService: locked");
        sendStatus(client.get(), tid, true);
        break;
    case O::Store: {
        shared::KeychainStoreRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r.service_[sizeof(r.service_) - 1] = r.account_[sizeof(r.account_) - 1] = r.secret_[sizeof(r.secret_) - 1] = '\0';
        if (keychain::put(r.service_, r.account_, r.secret_) == 0) {
            broadcastChanged();
            sendItem(client.get(), tid, true, r.service_, r.account_, r.secret_);
        } else sendStatus(client.get(), tid, false);
        ::explicit_bzero(&r, sizeof(r));
        break;
    }
    case O::Retrieve: {
        const auto [service, account] = lookup();
        const auto secret = keychain::get(service, account);
        sendItem(client.get(), tid, secret.has_value(), service, account, secret.value_or(""));
        break;
    }
    case O::Delete: {
        const auto [service, account] = lookup();
        const bool removed = keychain::state() == keychain::State::Open && keychain::erase(service, account);
        if (removed) broadcastChanged();
        sendStatus(client.get(), tid, removed, count());
        break;
    }
    case O::List: {
        shared::KeychainPageRequest r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        // (What's in it is shown once it's unlocked, not before.)
        const auto all = keychain::state() == keychain::State::Open ? keychain::names() : decltype(keychain::names()){};
        shared::KeychainListPage pg{};
        pg.total_ = static_cast<uint32_t>(all.size());
        pg.page_  = r.page_;
        if (r.page_ < all.size()) {
            pg.valid_    = 1u;
            pg.has_more_ = r.page_ + 1 < pg.total_ ? 1u : 0u;
            std::strncpy(pg.entry_.service_, all[r.page_].first.c_str(), sizeof(pg.entry_.service_) - 1);
            std::strncpy(pg.entry_.account_, all[r.page_].second.c_str(), sizeof(pg.entry_.account_) - 1);
        }
        shared::XBusMessage reply{};
        reply.transaction_id_ = tid;
        std::strncpy(reply.service_name_, "com.freebsdx.Keychain", sizeof(reply.service_name_) - 1);
        std::memcpy(reply.payload_, &pg, sizeof(pg));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    default: break;
    }
}

} // namespace fbx::xserver
