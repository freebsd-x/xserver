#include "xserver/consent_broker.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace fbx::xserver::consent {

namespace {

struct Held {
    std::weak_ptr<IpcSocket> client;
    shared::XBusMessage      msg;
};
using Key = std::pair<std::string, uint32_t>;   // (app, cap)

std::mutex                                                g_mu;
Replay                                                    g_replay;
std::map<std::pair<std::string, uint32_t>, std::vector<Held>> g_held;

std::map<std::pair<std::string, uint32_t>, std::string>      g_asked;

constexpr size_t kMaxHeld = 256;   // as many as may wait for xfetch: a map asks for 24 squares at once

// The questions still open, in the order they came. The shell has one card, so it's told
// of the first only; the next once that's answered.
std::vector<std::pair<Key, shared::AppSandboxConsentRequest>> g_open;

// The first question (g_mu held); one that no app waits for any more isn't asked.
std::optional<shared::AppSandboxConsentRequest> first() {
    while (!g_open.empty()) {
        const Key key = g_open.front().first;
        const auto it = g_held.find(key);
        if (it != g_held.end() && std::ranges::any_of(it->second, [](const Held& h) { return !h.client.expired(); }))
            return g_open.front().second;
        if (it != g_held.end()) g_held.erase(it);
        g_asked.erase(key);
        g_open.erase(g_open.begin());
    }
    return std::nullopt;
}

void show(const shared::AppSandboxConsentRequest& req) {
    LOG_INFO("Consent: asking whether {} may use capability {}", std::string_view(req.identifier_, ::strnlen(req.identifier_, sizeof(req.identifier_))), req.permission_);
    svc::broadcast("com.freebsdx.AppSandbox",
                   static_cast<uint32_t>(shared::AppSandboxOpcode::ConsentRequested), &req);
}

}  // namespace

void setReplay(Replay replay) noexcept {
    std::lock_guard lk(g_mu);
    g_replay = std::move(replay);
}

void hold(const std::string& app, const std::string& display_name, uint32_t cap,
          std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, const std::string& detail) noexcept {
    bool ask = false;
    shared::AppSandboxConsentRequest req{};
    std::strncpy(req.identifier_, app.c_str(), sizeof(req.identifier_) - 1);
    std::strncpy(req.display_name_, display_name.c_str(), sizeof(req.display_name_) - 1);
    req.permission_ = cap;
    std::strncpy(req.detail_, detail.c_str(), sizeof(req.detail_) - 1);
    {
        std::lock_guard lk(g_mu);
        auto& q = g_held[{app, cap}];
        const bool fresh = q.empty();       // one question per (app, cap) at a time
        if (q.size() < kMaxHeld) q.push_back({client, msg});
        if (fresh) {
            g_asked[{app, cap}] = detail;
            g_open.push_back({{app, cap}, req});
            ask = g_open.size() == 1;
        }
    }
    if (ask) show(req);
}

void askAgain() noexcept {
    std::optional<shared::AppSandboxConsentRequest> req;
    {
        std::lock_guard lk(g_mu);
        req = first();
    }
    if (req) show(*req);
}

void resolve(const std::string& app, uint32_t cap) noexcept {
    std::vector<Held> held;
    Replay replay;
    std::optional<shared::AppSandboxConsentRequest> next;
    {
        std::lock_guard lk(g_mu);
        auto it = g_held.find({app, cap});
        if (it == g_held.end()) return;
        held = std::move(it->second);
        g_held.erase(it);
        g_asked.erase({app, cap});
        const Key key{app, cap};
        const bool was_shown = !g_open.empty() && g_open.front().first == key;
        std::erase_if(g_open, [&](const auto& o) { return o.first == key; });
        if (was_shown) next = first();
        replay = g_replay;
    }
    if (next) show(*next);
    if (!replay) return;
    LOG_INFO("Consent: {} decided for capability {} — replaying {} held request(s)", app, cap, held.size());
    for (auto& h : held)
        if (auto c = h.client.lock()) replay(c, h.msg);   // a closed app's requests just drop
}

std::string asked(const std::string& app, uint32_t cap) noexcept {
    std::lock_guard lk(g_mu);
    auto it = g_asked.find({app, cap});
    return it == g_asked.end() ? std::string{} : it->second;
}

std::pair<std::string, uint32_t> shown() noexcept {
    std::lock_guard lk(g_mu);
    return g_open.empty() ? std::pair<std::string, uint32_t>{} : g_open.front().first;
}

size_t pending(const std::string& app, uint32_t cap) noexcept {
    std::lock_guard lk(g_mu);
    auto it = g_held.find({app, cap});
    return it == g_held.end() ? 0 : it->second.size();
}

}  // namespace fbx::xserver::consent
