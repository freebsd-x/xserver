#include "xserver/firewall_service.h"
#include "xserver/firewall.h"
#include "xserver/config_service.h"
#include "xserver/async_shell.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <cstring>
#include <string>
#include <sys/param.h>
#include <sys/module.h>
#include <sys/sysctl.h>
#include <sys/time.h>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
constexpr const char* kSvc = "com.freebsdx.Firewall";

// When the computer started: pf is as /etc/rc.conf has it after that.
std::string startedAt() {
    timeval t{};
    size_t n = sizeof(t);
    return ::sysctlbyname("kern.boottime", &t, &n, nullptr, 0) == 0 ? std::to_string(t.tv_sec) : "?";
}

shared::FirewallStatus build() {
    shared::FirewallStatus st{};
    // Reads need root; unprivileged → empty output → disabled/0 (honest).
    std::string info  = spawnArgvCapture({"pfctl", "-s", "info"});
    std::string rules = spawnArgvCapture({"pfctl", "-s", "rules"});
    const bool here = ConfigService::get("firewall.on", "") == startedAt();
    const bool loaded = ::modfind("pf") >= 0;
    const auto now = firewall::known(info, loaded, info.empty() && loaded ? runPrivilegedOp(privops::kFirewallState, "1") : -1, here);
    st.enabled_ = now.on ? 1u : 0u;
    st.unknown_ = now.sure ? 0u : 1u;
    st.rule_count_ = firewall::countRules(rules);
    uint32_t ba = 0;
    try { ba = std::stoul(ConfigService::get("firewall.block_all", "0")) ? 1u : 0u; } catch (...) {}
    st.block_all_ = here && now.on ? ba : 0u;   // (those rules are gone once the computer has started again)
    return st;
}

void sendStatus(std::shared_ptr<IpcSocket>& c, const shared::XBusMessage& req, uint32_t op) {
    if (!c) return;
    auto st = build();
    shared::XBusMessage m{};
    m.transaction_id_ = req.transaction_id_;
    std::strncpy(m.service_name_, kSvc, sizeof(m.service_name_) - 1);
    m.opcode_ = op;
    std::memcpy(m.payload_, &st, sizeof(st));
    c->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

void broadcastStatus() {
    auto st = build();
    shared::XBusMessage b{};
    std::strncpy(b.service_name_, kSvc, sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(shared::FirewallOpcode::StatusChanged);
    std::memcpy(b.payload_, &st, sizeof(st));
    BroadcastXBusMessage(b);
}
}  // namespace

bool FirewallService::on() { return ::modfind("pf") >= 0 && runPrivilegedOp(privops::kFirewallState, "1") == 1; }

void FirewallService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::FirewallOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetStatus:
        sendStatus(client, msg, static_cast<uint32_t>(O::GetStatus));
        break;
    case O::SetEnabled: {
        shared::FirewallEnableRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const char* arg = req.enabled_ ? "1" : "0";
        int r = runPrivilegedOp(privops::kFirewallEnable, arg);
        if (r == 0) {
            // Enabling reloads /etc/pf.conf and disabling turns pf off: either
            // way the emergency block-all ruleset is gone.
            ConfigService::set("firewall.block_all", "0");
            ConfigService::set("firewall.on", req.enabled_ ? startedAt() : "");
            LOG_INFO("FirewallService: pf {} via broker", req.enabled_ ? "enabled" : "disabled");
        } else {
            if (r != kBrokerUnreachable)
                LOG_WARN("FirewallService: broker refused pf enable/disable ({})", r);
            int rc = spawnArgvRun({"pfctl", req.enabled_ ? "-e" : "-d"});
            if (rc != 0) {
                LOG_INFO("FirewallService: pfctl needs root (not applied)");
                svc::tellUser("Firewall", "The firewall wasn't changed",
                              r == kBrokerUnreachable ? kNoRootHelper : "FreeBSD refused. Is there an /etc/pf.conf?");
            }
        }
        sendStatus(client, msg, static_cast<uint32_t>(O::SetEnabled));   // ack = fresh status
        broadcastStatus();
        break;
    }
    case O::BlockAllInbound: {
        // Load the block-all-inbound ruleset as root; the flag only records
        // what actually took effect. Re-enabling the firewall undoes it.
        int r = runPrivilegedOp(privops::kFirewallBlockIn, "1");
        if (r == 0) {
            ConfigService::set("firewall.block_all", "1");
            ConfigService::set("firewall.on", startedAt());
            LOG_INFO("FirewallService: all inbound traffic blocked via broker");
        } else {
            LOG_WARN("FirewallService: can't block inbound ({})",
                     r == kBrokerUnreachable ? "broker unavailable — needs root" : "broker refused");
            svc::tellUser("Firewall", "Connections weren't blocked",
                          r == kBrokerUnreachable ? kNoRootHelper : "FreeBSD refused to load the rules.");
        }
        sendStatus(client, msg, static_cast<uint32_t>(O::BlockAllInbound));
        broadcastStatus();
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
