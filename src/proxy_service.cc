#include "xserver/wire_string.h"
#include "shared/app_data.h"
#include "xserver/proxy_service.h"
#include "xserver/net_config.h"
#include "xserver/replace_file.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {
std::string statePath() {
    return fbx::shared::appdata::desktop("proxy");
}

shared::ProxyConfig load() {
    std::ifstream f(statePath());
    if (!f.is_open()) return shared::ProxyConfig{};
    std::stringstream ss; ss << f.rdbuf();
    return netcfg::parseProxy(ss.str());
}

// Mirror the proxy into the compositor env so launched apps inherit it. Manual
// mode sets http(s)_proxy + no_proxy; Off/Auto clear them.
void applyEnv(const shared::ProxyConfig& p) {
    if (p.mode_ == 2 /*Manual*/ && p.http_host_[0]) {
        std::string url = "http://" + wireString(p.http_host_) + ":" +
                          std::to_string(p.http_port_);
        setenv("http_proxy", url.c_str(), 1);
        std::string surl = "http://" + wireString(p.http_host_) + ":" +
                           std::to_string(p.https_port_ ? p.https_port_ : p.http_port_);
        setenv("https_proxy", surl.c_str(), 1);
        if (p.no_proxy_[0]) setenv("no_proxy", wireString(p.no_proxy_).c_str(), 1);
        else unsetenv("no_proxy");                              // (the list before this one)
    } else {
        unsetenv("http_proxy"); unsetenv("https_proxy"); unsetenv("no_proxy");
    }
}

void reply(IpcSocket* client, uint32_t tid, shared::ProxyOpcode op,
           const shared::ProxyConfig& cfg) {
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    std::strncpy(m.service_name_, "com.freebsdx.Proxy", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &cfg, sizeof(cfg));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
}  // namespace

void ProxyService::init() noexcept {
    // (Off: a proxy the user's own login set up stays.)
    if (const auto p = load(); p.mode_ == 2) applyEnv(p);
}

void ProxyService::handleMessage(const shared::XBusMessage& msg,
                                 std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ProxyOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetConfig:
        reply(client.get(), msg.transaction_id_, O::GetConfig, load());
        break;
    case O::SetConfig: {
        shared::ProxyConfig cfg{};
        std::memcpy(&cfg, msg.payload_, sizeof(cfg));
        // NUL-terminate untrusted char fields before use.
        cfg.pac_url_[sizeof(cfg.pac_url_) - 1]     = '\0';
        cfg.http_host_[sizeof(cfg.http_host_) - 1] = '\0';
        cfg.no_proxy_[sizeof(cfg.no_proxy_) - 1]   = '\0';

        if (!replaceFile(statePath(), netcfg::serializeProxy(cfg))) {
            LOG_WARN("ProxyService: the proxy couldn't be saved");
            svc::tellUser("Network", "The proxy isn't saved", "Couldn't be saved. Is the disk full?");
        }
        applyEnv(cfg);
        LOG_INFO("ProxyService: mode set to {}", cfg.mode_);

        reply(client.get(), msg.transaction_id_, O::SetConfig, cfg);

        shared::XBusMessage bcast{};
        std::strncpy(bcast.service_name_, "com.freebsdx.Proxy",
                     sizeof(bcast.service_name_) - 1);
        bcast.opcode_ = static_cast<uint32_t>(O::ConfigChanged);
        std::memcpy(bcast.payload_, &cfg, sizeof(cfg));
        BroadcastXBusMessage(bcast);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
