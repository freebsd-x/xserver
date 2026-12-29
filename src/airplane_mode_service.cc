#include "xserver/refused.h"
#include "xserver/xbus_reply.h"
#include "xserver/airplane_mode_service.h"
#include "xserver/toggle_store.h"
#include "xserver/config_service.h"
#include "xserver/priv_broker.h"
#include "shared/logger.h"

#include <cstring>
#include <sstream>
#include <string>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
shared::AirplaneModeState load() {
    shared::AirplaneModeState st{};
    uint32_t v[3] = {0, 0, 0};
    toggle::loadInts("airplane", v, 3);
    st.enabled_ = v[0]; st.wifi_was_on_ = v[1]; st.bt_was_on_ = v[2];
    return st;
}
AirplaneModeService::Radios g_radios;

// As it is. Both come on with the computer, and Wi-Fi may be turned on by itself: it's no
// airplane mode then, and was still said to be. (Bluetooth alone may be on in it: headphones
// on a flight. Only where there was no Wi-Fi to turn off does it go by that.)
shared::AirplaneModeState now() {
    shared::AirplaneModeState st = load();
    if (!st.enabled_) return st;
    const bool back = !g_radios.wifi().empty() ||
                      (ConfigService::get("airplane.wlan_down").empty() && st.bt_was_on_ && g_radios.bluetooth().value_or(false));
    if (!back) return st;
    st.enabled_ = 0;
    ConfigService::set("airplane.wlan_down", "");
    uint32_t v[3] = {0, st.wifi_was_on_, st.bt_was_on_};
    toggle::saveInts("airplane", v, 3);
    LOG_INFO("AirplaneMode: over, a radio is on");
    return st;
}

void reply(IpcSocket* c, uint32_t tid, shared::AirplaneModeOpcode op,
           const shared::AirplaneModeState& st) {
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    std::strncpy(m.service_name_, "com.freebsdx.AirplaneMode", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &st, sizeof(st));
    c->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
}  // namespace

void AirplaneModeService::init(Radios radios) noexcept { g_radios = std::move(radios); }

void AirplaneModeService::handleMessage(const shared::XBusMessage& msg,
                                        std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AirplaneModeOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetState:
        reply(client.get(), msg.transaction_id_, O::GetState, now());
        break;
    case O::SetEnabled: {
        shared::AirplaneModeEnableRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        shared::AirplaneModeState st = now();
        if (req.enabled_ && !st.enabled_) {
            // Take down the Wi-Fi interfaces that are up, and remember them; then Bluetooth.
            const auto up = g_radios.wifi();
            std::string downed;
            bool ok = true;
            for (const auto& ifc : up) {
                int r = g_radios.set_wifi(ifc, false);
                if (r != 0) {
                    ok = false;
                    LOG_WARN("AirplaneMode: can't take {} down ({})", ifc,
                             r == kBrokerUnreachable ? "broker unavailable — needs root" : "broker refused");
                    tellRefused("Network", "Airplane mode wasn't turned on", r, "FreeBSD refused. The system log may say why.");
                    break;
                }
                downed += (downed.empty() ? "" : ",") + ifc;
            }
            if (ok) {
                st.enabled_ = 1;
                st.wifi_was_on_ = up.empty() ? 0u : 1u;
                const bool bt = g_radios.bluetooth().value_or(false);
                st.bt_was_on_ = bt && g_radios.set_bluetooth(false) ? 1u : 0u;
                if (bt && !st.bt_was_on_) svc::tellUser("Bluetooth", "Bluetooth is still on", "It couldn't be turned off with airplane mode. Turn it off in Quick Settings.");
                ConfigService::set("airplane.wlan_down", downed);
                LOG_INFO("AirplaneMode: on (Wi-Fi off: {}; Bluetooth {})", downed.empty() ? "none was up" : downed,
                         st.bt_was_on_ ? "off" : bt ? "still on" : "wasn't on");
            } else {
                // Restore what we already took down; stay off.
                std::istringstream in(downed);
                for (std::string ifc; std::getline(in, ifc, ',');) (void)g_radios.set_wifi(ifc, true);
            }
        } else if (!req.enabled_ && st.enabled_) {
            // Bring back exactly what airplane mode turned off.
            std::istringstream in(ConfigService::get("airplane.wlan_down"));
            for (std::string ifc; std::getline(in, ifc, ',');)
                if (g_radios.set_wifi(ifc, true) != 0)
                    LOG_WARN("AirplaneMode: can't bring {} back up", ifc);
            ConfigService::set("airplane.wlan_down", "");
            st.enabled_ = 0;
            if (st.bt_was_on_ && !g_radios.set_bluetooth(true)) LOG_WARN("AirplaneMode: can't turn Bluetooth on again");
            LOG_INFO("AirplaneMode: off");
        }
        uint32_t v[3] = {st.enabled_, st.wifi_was_on_, st.bt_was_on_};
        toggle::saveInts("airplane", v, 3);
        reply(client.get(), msg.transaction_id_, O::SetEnabled, st);

        shared::XBusMessage b{};
        std::strncpy(b.service_name_, "com.freebsdx.AirplaneMode", sizeof(b.service_name_) - 1);
        b.opcode_ = static_cast<uint32_t>(O::StateChanged);
        std::memcpy(b.payload_, &st, sizeof(st));
        BroadcastXBusMessage(b);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
