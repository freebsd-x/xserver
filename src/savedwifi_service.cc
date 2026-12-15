#include "xserver/savedwifi_service.h"
#include "xserver/wifi_saved.h"
#include "xserver/wifi_commands.h"
#include "xserver/wpa_ctrl.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/wire_string.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {

// The first wlan interface wpa_supplicant runs on (it keeps a socket per interface).
std::string wlan() {
    std::error_code ec;
    std::string first;
    for (const auto& f : std::filesystem::directory_iterator("/var/run/wpa_supplicant", ec)) {
        std::string n = f.path().filename().string();
        if (n.compare(0, 4, "wlan") == 0 && wpa::validIface(n) && (first.empty() || n < first)) first = std::move(n);
    }
    return first;
}

// What wpa_supplicant knows. The file itself has the passwords in it and is
// root's alone; this has the names and is for anyone in its group.
std::vector<wifi::KnownNet> known(const std::string& ifn) {
    return ifn.empty() ? std::vector<wifi::KnownNet>{} : wifi::parseListNetworks(wpa::request(ifn, "LIST_NETWORKS"));
}

std::vector<wifi::SavedNet> readSaved() {
    const std::string ifn = wlan();
    std::vector<wifi::SavedNet> out;
    for (const auto& k : known(ifn)) {
        if (std::any_of(out.begin(), out.end(), [&](const auto& o) { return o.ssid == k.ssid; })) continue;
        wifi::SavedNet n;
        n.ssid = k.ssid;
        n.security = wifi::securityFromKeyMgmt(wpa::request(ifn, "GET_NETWORK " + k.id + " key_mgmt"));
        n.auto_connect = k.disabled ? 0u : 1u;
        out.push_back(std::move(n));
    }
    return out;
}

void answer(IpcSocket* client, uint32_t tid, shared::SavedWifiOpcode op, int rc) {
    const char* why = "";
    switch (rc) {
    case 0: break;
    case -ENOENT: why = "That network isn't saved any more."; break;
    case -EINVAL: why = "Restart the computer first, to finish the last update."; break;   // an older xsessiond
    case kBrokerUnreachable: why = "The system service (xsessiond) isn't running."; break;
    default: why = "The list of saved networks couldn't be changed."; break;
    }
    shared::SavedWifiResult res{};
    res.ok_ = rc == 0 ? 1u : 0u;
    std::strncpy(res.message_, why, sizeof(res.message_) - 1);
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    std::strncpy(m.service_name_, "com.freebsdx.SavedWifi", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &res, sizeof(res));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
    shared::XBusMessage b{};   // panels ask again (a switch that couldn't be set goes back)
    std::strncpy(b.service_name_, "com.freebsdx.SavedWifi", sizeof(b.service_name_) - 1);
    b.opcode_ = static_cast<uint32_t>(shared::SavedWifiOpcode::SavedListChanged);
    BroadcastXBusMessage(b);
}

// In the system's own list first (the root daemon), so it's still so after a
// restart, then in the running wpa_supplicant. A network joined from the desktop is
// only in the latter, which is no error.
int change(const std::string& ssid, wifi::SavedEdit edit) {
    const std::string hex = wifi::ssidHex(ssid);
    const int rc = edit == wifi::SavedEdit::Forget ? runPrivilegedOp(privops::kWifiForget, hex)
                 : runPrivilegedOp(privops::kWifiAuto, (edit == wifi::SavedEdit::AutoOn ? "1:" : "0:") + hex);
    if (rc != 0 && rc != -ENOENT) return rc;
    const std::string ifn = wlan();
    bool done = rc == 0;
    for (const auto& k : known(ifn)) {
        if (k.ssid != ssid) continue;
        // "disabled" is only looked at when choosing a network: the one in use now
        // stays connected.
        const std::string cmd = edit == wifi::SavedEdit::Forget ? "REMOVE_NETWORK " + k.id
                              : edit == wifi::SavedEdit::AutoOn ? "ENABLE_NETWORK " + k.id
                                                                : "SET_NETWORK " + k.id + " disabled 1";
        if (wpa::request(ifn, cmd).rfind("OK", 0) == 0) done = true;
    }
    return done ? 0 : -ENOENT;
}

}  // namespace

void SavedWifiService::handleMessage(const shared::XBusMessage& msg,
                                     std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::SavedWifiOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListSaved: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        auto nets = readSaved();

        shared::SavedWifiPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(nets.size());
        if (page < nets.size()) {
            const wifi::SavedNet& n = nets[page];
            std::memcpy(pg.ssid_, n.ssid.data(), std::min(n.ssid.size(), sizeof(pg.ssid_)));   // all 32 may be used
            pg.security_type_  = n.security;
            pg.auto_connect_   = n.auto_connect;
            pg.last_connected_ = 0;  // wpa_supplicant.conf doesn't record this
            pg.valid_          = 1;
        }
        pg.has_more_ = (page + 1 < nets.size()) ? 1u : 0u;

        shared::XBusMessage reply{};
        reply.transaction_id_ = msg.transaction_id_;
        std::strncpy(reply.service_name_, "com.freebsdx.SavedWifi",
                     sizeof(reply.service_name_) - 1);
        reply.opcode_ = static_cast<uint32_t>(O::ListSaved);
        std::memcpy(reply.payload_, &pg, sizeof(pg));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)});
        break;
    }
    case O::SetAutoConnect: {
        shared::SavedWifiAutoConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        answer(client.get(), msg.transaction_id_, O::SetAutoConnect,
               change(wireString(req.ssid_), req.auto_connect_ ? wifi::SavedEdit::AutoOn : wifi::SavedEdit::AutoOff));
        break;
    }
    case O::ForgetNetwork: {
        shared::SavedWifiForgetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        answer(client.get(), msg.transaction_id_, O::ForgetNetwork, change(wireString(req.ssid_), wifi::SavedEdit::Forget));
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
