#include "xserver/helper_road.h"
#include "shared/logger.h"
#include "xserver/shared_text.h"
#include "xserver/told_text.h"

#include <poll.h>

#include <algorithm>
#include <cstring>

namespace fbx::xserver {

namespace {

std::string_view serviceOf(const shared::XBusMessage& m) {
    return {m.service_name_, ::strnlen(m.service_name_, sizeof(m.service_name_))};
}
std::span<const uint8_t> bytes(const shared::XBusMessage& m) { return {reinterpret_cast<const uint8_t*>(&m), sizeof(m)}; }
bool wouldBlock(const std::error_code& e) { return e.value() == EAGAIN || e.value() == EWOULDBLOCK || e.value() == ENOBUFS; }

constexpr size_t kMostTold = 8192, kMostDue = 4 << 20;

}  // namespace

bool HelperRoad::serves(std::string_view service) const noexcept { return std::ranges::find(services_, service) != services_.end(); }

bool HelperRoad::running() const noexcept {
    std::lock_guard lk(mu_);
    return helper_ && !gone_;
}

void HelperRoad::answerNothing(const Waiting& w) noexcept {
    const auto client = w.client.lock();
    if (!client) return;
    shared::XBusMessage m{};
    m.transaction_id_ = w.txn;
    m.opcode_ = w.opcode;
    std::memcpy(m.service_name_, w.service.data(), std::min(w.service.size(), sizeof(m.service_name_) - 1));
    (void)client->sendMessage(bytes(m));
}

bool HelperRoad::startLocked() noexcept {
    if (gone_) endLocked();
    if (helper_) return true;
    const auto now = hooks_.now();
    while (!starts_.empty() && now - starts_.front() > std::chrono::minutes(1)) starts_.pop_front();
    if (starts_.size() >= static_cast<size_t>(kMostStarts)) {
        if (!told_ && hooks_.gave_up) hooks_.gave_up();
        told_ = true;
        return false;
    }
    starts_.push_back(now);
    UniqueFd fd = hooks_.start();
    if (!fd.isValid()) return false;
    told_   = false;
    helper_ = std::make_shared<IpcSocket>(std::move(fd));
    hooks_.watch(helper_->fd());
    return true;
}

// On the event loop: it hung up. Those who wait won't be answered any more.
void HelperRoad::endLocked() noexcept {
    if (!helper_) return;
    LOG_WARN("The data helper ended, with {} questions open", waiting_.size());
    hooks_.unwatch(helper_->fd());
    helper_.reset();
    gone_ = false;
    unsent_.clear();
    due_.reset();
    const auto open = std::move(waiting_);
    waiting_.clear();
    for (const auto& [number, w] : open) answerNothing(w);
    if (hooks_.ended) hooks_.ended();
}

void HelperRoad::sendUnsentLocked() noexcept {
    if (!helper_ || gone_) return;
    if (helper_->hasUnsent() && !helper_->flushUnsent()) return;
    while (!unsent_.empty()) {
        const auto sent = helper_->sendMessage(bytes(unsent_.front().msg), unsent_.front().fd.get());
        if (!sent && wouldBlock(sent.error())) return;            // (in order: the others wait too)
        if (!sent) { gone_ = true; return; }
        unsent_.pop_front();
    }
}

void HelperRoad::sendLocked(const shared::XBusMessage& msg, UniqueFd fd) noexcept {
    unsent_.push_back({msg, std::move(fd)});
    sendUnsentLocked();
}

void HelperRoad::ask(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept try {
    std::lock_guard lk(mu_);
    Waiting w{client, msg.transaction_id_, std::string(serviceOf(msg)), msg.opcode_};
    if (!serves(w.service) || unsent_.size() >= kMostUnsent || !startLocked()) return answerNothing(w);
    while (waiting_.size() >= kMostWaiting) waiting_.erase(waiting_.begin());   // (never answered: it knew no such question)
    shared::XBusMessage m = msg;
    m.transaction_id_ = number() | (client->isTrusted() ? FromDesktop : 0u) |
                        (hooks_.assistant && hooks_.assistant(w.service, *client) ? FromAssistant : 0u);
    waiting_[m.transaction_id_] = std::move(w);
    sendLocked(m, std::move(fd));
} catch (const std::exception& e) {
    LOG_ERROR("The data helper couldn't be asked: {}", e.what());
}

void HelperRoad::heardLocked(const shared::XBusMessage& msg, const UniqueFd& fd) noexcept {
    const auto service = serviceOf(msg);
    if (msg.magic_ != shared::XBUS_MAGIC) return;
    if (service == kControl) {
        if (msg.opcode_ == static_cast<uint32_t>(Control::Flush)) flushed_ = msg.transaction_id_;
        if (msg.opcode_ == static_cast<uint32_t>(Control::Tell) && hooks_.tell)
            if (auto told = unpackTold(fromShared(fd.get(), kMostTold).value_or(""))) hooks_.tell(std::move(*told));
        if (msg.opcode_ == static_cast<uint32_t>(Control::Due) && due_) {
            due_.reset();
            Span span{};
            std::memcpy(&span, msg.payload_, sizeof(span));
            if (hooks_.due) hooks_.due(span, fromShared(fd.get(), kMostDue).value_or(""));
        }
        return;
    }
    if (msg.transaction_id_ == 0) {
        if (serves(service) && hooks_.broadcast) hooks_.broadcast(msg);
        return;
    }
    const auto it = waiting_.find(msg.transaction_id_);
    if (it == waiting_.end() || it->second.service != service) return;
    const Waiting w = std::move(it->second);
    waiting_.erase(it);
    const auto client = w.client.lock();
    if (!client) return;
    shared::XBusMessage m = msg;
    m.transaction_id_ = w.txn;
    (void)client->sendSurely(bytes(m), false, fd.get());
}

void HelperRoad::readLocked() noexcept {
    while (helper_ && !gone_) {
        auto r = helper_->receiveMessage();
        if (!r) {
            if (!wouldBlock(r.error())) gone_ = true;
            return;
        }
        if (r->first.size() < sizeof(shared::XBusMessage)) continue;
        shared::XBusMessage m;
        std::memcpy(&m, r->first.data(), sizeof(m));
        heardLocked(m, r->second);
    }
}

void HelperRoad::readable() noexcept try {
    std::lock_guard lk(mu_);
    readLocked();
    sendUnsentLocked();
    if (gone_) endLocked();
} catch (const std::exception& e) {
    LOG_ERROR("The data helper couldn't be heard: {}", e.what());
}

void HelperRoad::tick() noexcept {
    readable();
    std::lock_guard lk(mu_);
    if (!due_ || ++*due_ < kDueTicks) return;
    LOG_ERROR("The data helper doesn't answer; it's started again");
    endLocked();
}

void HelperRoad::askDue(Span span) noexcept try {
    std::lock_guard lk(mu_);
    if (due_ || !startLocked()) return;
    shared::XBusMessage m{};
    std::strncpy(m.service_name_, kControl, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(Control::Due);
    m.transaction_id_ = number();
    std::memcpy(m.payload_, &span, sizeof(span));
    due_ = 0;
    sendLocked(m, {});
} catch (const std::exception& e) {
    LOG_ERROR("The data helper couldn't be asked for reminders: {}", e.what());
}

void HelperRoad::reread(const std::string& app) noexcept try {
    std::lock_guard lk(mu_);
    if (!helper_ || gone_) return;                                // (it reads it afresh when it starts)
    shared::XBusMessage m{};
    std::strncpy(m.service_name_, kControl, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(Control::Reread);
    std::memcpy(m.payload_, app.data(), std::min(app.size(), sizeof(m.payload_) - 1));
    sendLocked(m, {});
} catch (const std::exception& e) {
    LOG_ERROR("The data helper couldn't be told: {}", e.what());
}

bool HelperRoad::flush(int milliseconds) noexcept try {
    const auto until = Clock::now() + std::chrono::milliseconds(milliseconds);
    uint32_t mine = 0;
    for (;;) {
        std::shared_ptr<IpcSocket> helper;
        {
            std::lock_guard lk(mu_);
            if (!helper_ || gone_) return mine == 0;              // (none runs, nothing waits; or it ended meanwhile)
            if (mine == 0) {
                mine = number();
                shared::XBusMessage m{};
                std::strncpy(m.service_name_, kControl, sizeof(m.service_name_) - 1);
                m.opcode_ = static_cast<uint32_t>(Control::Flush);
                m.transaction_id_ = mine;
                sendLocked(m, {});
            }
            readLocked();                                         // (the event loop may be the one that waits here)
            sendUnsentLocked();
            if (flushed_ == mine) return true;
            helper = helper_;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
        if (left <= 0) return false;
        pollfd p{helper->fd(), POLLIN, 0};
        (void)::poll(&p, 1, static_cast<int>(std::min<long long>(left, 50)));
    }
} catch (const std::exception& e) {
    LOG_ERROR("The data helper couldn't be waited for: {}", e.what());
    return false;
}

}  // namespace fbx::xserver
