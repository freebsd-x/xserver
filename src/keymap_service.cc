#include "xserver/keymap_service.h"
#include "xserver/computer_defaults.h"
#include "xserver/keymap.h"
#include "xserver/config_service.h"
#include "shared/logger.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
std::function<bool(const std::string&, const std::string&)> g_apply;
std::function<void(uint32_t, uint32_t)> g_repeat;

uint32_t number(const char* key, uint32_t otherwise) {
    const std::string v = ConfigService::get(key, "");
    return v.empty() ? otherwise : static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
}

// The person's own, or what the computer was set up with. (A variant belongs to its layout:
// never one's with the other's.)
struct Layout { std::string layout, variant; };
Layout layoutNow() {
    if (std::string own = ConfigService::get("keymap.layout", ""); !own.empty()) return {std::move(own), ConfigService::get("keymap.variant", "")};
    const auto& d = computerDefaults();
    return d.layout.empty() ? Layout{"us", ConfigService::get("keymap.variant", "")} : Layout{d.layout, d.variant};
}

shared::KeyRepeatState repeatNow() { return KeymapService::repeatWithin(number("keyboard.repeat_delay", 500), number("keyboard.repeat_interval", 33)); }

template <typename T>
void answer(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& to, const T& what) {
    if (!client) return;
    shared::XBusMessage m{};
    m.transaction_id_ = to.transaction_id_;
    std::strncpy(m.service_name_, "com.freebsdx.Keymap", sizeof(m.service_name_) - 1);
    m.opcode_ = to.opcode_;
    static_assert(sizeof(what) == sizeof(m.payload_));
    std::memcpy(m.payload_, &what, sizeof(what));
    (void)client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
}  // namespace

shared::KeyRepeatState KeymapService::repeatWithin(uint32_t delay_ms, uint32_t interval_ms) noexcept {
    shared::KeyRepeatState r{};
    r.delay_ms_ = std::clamp(delay_ms, 150u, 2000u);
    r.interval_ms_ = std::clamp(interval_ms, 15u, 500u);
    return r;
}

void KeymapService::init(std::function<bool(const std::string&, const std::string&)> apply, std::function<void(uint32_t, uint32_t)> repeat) noexcept {
    g_apply = std::move(apply);
    g_repeat = std::move(repeat);
    if (const auto r = repeatNow(); g_repeat) g_repeat(r.delay_ms_, r.interval_ms_);
    auto [layout, variant] = layoutNow();
    if (!keymap::isValidLayout(layout) || !keymap::isValidVariant(variant)) { layout = "us"; variant.clear(); }
    LOG_INFO("KeymapService: layout '{}' variant '{}'", layout, variant);
    if (g_apply && !g_apply(layout, variant) && layout != "us") g_apply("us", "");
}

void KeymapService::handleMessage(const shared::XBusMessage& msg,
                                  std::shared_ptr<IpcSocket> client) noexcept {
    using Op = shared::KeymapOpcode;
    const auto op = static_cast<Op>(msg.opcode_);
    if (op == Op::GetLayout) {
        shared::KeymapRequest now{};
        const auto [layout, variant] = layoutNow();
        std::strncpy(now.layout_, layout.c_str(), sizeof(now.layout_) - 1);
        std::strncpy(now.variant_, variant.c_str(), sizeof(now.variant_) - 1);
        return answer(client, msg, now);
    }
    if (op == Op::SetRepeat) {
        shared::KeyRepeatState r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r = repeatWithin(r.delay_ms_, r.interval_ms_);
        ConfigService::set("keyboard.repeat_delay", std::to_string(r.delay_ms_));
        ConfigService::set("keyboard.repeat_interval", std::to_string(r.interval_ms_));
        if (g_repeat) g_repeat(r.delay_ms_, r.interval_ms_);
    }
    if (op == Op::GetRepeat || op == Op::SetRepeat) return answer(client, msg, repeatNow());
    if (op != Op::SetLayout) return;   // (no direct reply: the confirmation is the broadcast)

    shared::KeymapRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    req.layout_[sizeof(req.layout_) - 1]   = '\0';
    req.variant_[sizeof(req.variant_) - 1] = '\0';

    if (!keymap::isValidLayout(req.layout_) || !keymap::isValidVariant(req.variant_)) {
        LOG_WARN("KeymapService: rejected invalid layout '{}' variant '{}'",
                 req.layout_, req.variant_);
        return;   // don't persist or confirm a bogus layout
    }

    if (g_apply && !g_apply(req.layout_, req.variant_)) {
        LOG_WARN("KeymapService: XKB has no layout '{}' variant '{}'", req.layout_, req.variant_);
        return;   // nothing changed; don't persist or confirm it
    }
    ConfigService::set("keymap.layout",  req.layout_);
    ConfigService::set("keymap.variant", req.variant_);
    LOG_INFO("KeymapService: layout set to '{}' variant '{}'", req.layout_, req.variant_);

    // Confirm via LayoutChanged broadcast (echo the request).
    shared::XBusMessage b{};
    std::strncpy(b.service_name_, "com.freebsdx.Keymap", sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(shared::KeymapOpcode::LayoutChanged);
    std::memcpy(b.payload_, &req, sizeof(req));
    BroadcastXBusMessage(b);
}

}  // namespace fbx::xserver
