#include "xserver/app_sandbox_service.h"
#include "xserver/config_service.h"
#include "xserver/consent_broker.h"
#include "xserver/fetch_policy.h"
#include "xserver/local_ai_service.h"
#include "xserver/desktop_services.h"
#include "shared/logger.h"

#include <cstring>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

PermissionStore& AppSandboxService::store() noexcept {
    static PermissionStore s;
    return s;
}

void AppSandboxService::init() noexcept {
    store().load();
    LOG_INFO("AppSandboxService: ready ({} apps with overrides)", store().list().size());
}

bool AppSandboxService::decided(const std::string& app, PermissionStore::Capability cap) noexcept {
    return store().decided(app, cap);
}

static std::string hostsKey(const std::string& app) { return "network.hosts." + app; }
static std::string serversKey(const std::string& app) { return "network.servers." + app; }

std::string AppSandboxService::allowedServers(const std::string& app) noexcept {
    return ConfigService::get(serversKey(app), "");
}

// (A setting's value is one line, so spaces part them there.)
std::string AppSandboxService::allowedHosts(const std::string& app) noexcept {
    std::string v = ConfigService::get(hostsKey(app), "");
    for (char& c : v) if (c == ' ') c = '\n';
    return v;
}

bool AppSandboxService::isAllowed(const std::string& app,
                                  PermissionStore::Capability cap) noexcept {
    return store().isAllowed(app, cap);
}

void AppSandboxService::setPermission(const std::string& app, PermissionStore::Capability cap,
                                      bool allowed) noexcept {
    if (!store().set(app, cap, allowed)) return;
    LOG_INFO("AppSandboxService: {} cap {} -> {}", app, static_cast<uint32_t>(cap),
             allowed ? "grant" : "revoke");
    // Broadcast so the shell re-fetches (no payload per protocol).
    shared::XBusMessage bcast{};
    std::strncpy(bcast.service_name_, "com.freebsdx.AppSandbox", sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::AppSandboxOpcode::PermsChanged);
    BroadcastXBusMessage(bcast);
}

void AppSandboxService::forgetApp(const std::string& app) noexcept {
    store().forget(app);
    shared::XBusMessage bcast{};
    std::strncpy(bcast.service_name_, "com.freebsdx.AppSandbox", sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::AppSandboxOpcode::PermsChanged);
    BroadcastXBusMessage(bcast);
}

void AppSandboxService::sendPage(IpcSocket* client, uint32_t tid, uint32_t page) noexcept {
    const auto apps = store().list();
    shared::AppSandboxPage pg{};
    pg.page_  = page;
    pg.total_ = static_cast<uint32_t>(apps.size());
    if (page < apps.size()) {
        const auto& a = apps[page];
        pg.valid_ = 1u;
        std::strncpy(pg.identifier_,   a.app.c_str(), sizeof(pg.identifier_) - 1);
        std::string name = a.app;
        for (const auto& i : installedApps()) if (i.id == a.app) name = i.name;
        std::strncpy(pg.display_name_, name.c_str(), sizeof(pg.display_name_) - 1);
        for (uint32_t c = 0; c < PermissionStore::kNumCaps; ++c)
            if (store().decided(a.app, static_cast<PermissionStore::Capability>(c))) pg.decided_ |= 1u << c;
        pg.net_allowed_ = a.allowed[PermissionStore::Net]        ? 1u : 0u;
        pg.cam_allowed_ = a.allowed[PermissionStore::Camera]     ? 1u : 0u;
        pg.mic_allowed_ = a.allowed[PermissionStore::Microphone] ? 1u : 0u;
        pg.fs_allowed_  = a.allowed[PermissionStore::Filesystem] ? 1u : 0u;
        pg.gpu_allowed_ = a.allowed[PermissionStore::Gpu]        ? 1u : 0u;
        pg.screencap_allowed_ = a.allowed[PermissionStore::ScreenCapture] ? 1u : 0u;
    }
    pg.has_more_ = (page + 1 < apps.size()) ? 1u : 0u;

    shared::XBusMessage reply{};
    reply.transaction_id_ = tid;   // echo so the client's Call callback matches
    std::strncpy(reply.service_name_, "com.freebsdx.AppSandbox",
                 sizeof(reply.service_name_) - 1);
    reply.opcode_ = static_cast<uint32_t>(shared::AppSandboxOpcode::ListApps);
    std::memcpy(reply.payload_, &pg, sizeof(pg));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
}

void AppSandboxService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::AppSandboxOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListApps: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        sendPage(client.get(), msg.transaction_id_, page);
        break;
    }
    case O::SetPermission: {
        shared::AppSandboxPermRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.identifier_[sizeof(req.identifier_) - 1] = '\0';
        if (req.permission_ == shared::kConsentLocalAi) {    // (for this once: nothing's kept)
            LocalAiService::answered(req.allowed_ != 0);
            consent::resolve(req.identifier_, req.permission_);   // (replayed in here)
            LocalAiService::answerOver();
        } else if (req.permission_ < PermissionStore::kNumCaps) {
            // Agreed to what the card showed, not to what the manifest says by now.
            if (std::string hosts = consent::asked(req.identifier_, req.permission_);
                req.permission_ == PermissionStore::Net && req.allowed_ != 0 && !hosts.empty()) {
                if (fetch_policy::isServerEntry(hosts)) {   // a server it chose, kept beside the others
                    ConfigService::set(serversKey(req.identifier_),
                                       fetch_policy::addServer(allowedServers(req.identifier_), hosts));
                } else {
                    for (char& c : hosts) if (c == '\n') c = ' ';
                    ConfigService::set(hostsKey(req.identifier_), hosts);
                }
            }
            setPermission(req.identifier_, static_cast<PermissionStore::Capability>(req.permission_),
                          req.allowed_ != 0);
            // The answer to a first-use prompt (or a change in Settings):
            // replay any request that was waiting on it.
            consent::resolve(req.identifier_, req.permission_);
        }
        break;
    }
    default:
        break;
    }
}

}  // namespace fbx::xserver
