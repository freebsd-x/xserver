#include <vector>
#include <algorithm>
#include <filesystem>
#include "xserver/aside.h"
#include "xserver/vpn_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/shell_util.h"
#include "xserver/async_shell.h"
#include "shared/logger.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/vpn_conf.h"
#include "xserver/xbus_reply.h"
#include <cerrno>
#include <fstream>
#include <strings.h>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>
#include <iostream>
#include <sys/stat.h>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

static std::string runCmd(std::vector<std::string> args) noexcept {
    // Async + cached: `wg show`/ifconfig status queries must never block the
    // single-threaded compositor event loop (all callers here are read-only).
    return g_asyncShell.get(std::move(args));
}

// Parse `wg show <iface>` output for endpoint and transfer bytes.
static void parseWgShow(const std::string& out, shared::VpnStatus& st) noexcept {
    std::istringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
        // Trim leading whitespace
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos) continue;
        std::string l = line.substr(start);

        if (l.rfind("endpoint:", 0) == 0) {
            std::string ep = l.substr(9);
            size_t s = ep.find_first_not_of(" \t");
            if (s != std::string::npos)
                std::strncpy(st.endpoint_, ep.c_str() + s, sizeof(st.endpoint_) - 1);
        }
        else if (l.rfind("transfer:", 0) == 0) {
            // "transfer: 1.23 KiB received, 456 B sent"
            double rx_val = 0.0, tx_val = 0.0;
            char rx_unit[8]{}, tx_unit[8]{};
            // sscanf the two numeric values
            if (sscanf(l.c_str(), "transfer: %lf %7s received, %lf %7s sent",
                       &rx_val, rx_unit, &tx_val, tx_unit) == 4) {
                auto toBytes = [](double v, const char* u) -> uint64_t {
                    std::string us(u);
                    if (us == "KiB") return static_cast<uint64_t>(v * 1024);
                    if (us == "MiB") return static_cast<uint64_t>(v * 1024 * 1024);
                    if (us == "GiB") return static_cast<uint64_t>(v * 1024 * 1024 * 1024);
                    if (us == "TiB") return static_cast<uint64_t>(v * 1024 * 1024 * 1024 * 1024);
                    return static_cast<uint64_t>(v);
                };
                st.rx_bytes_ = toBytes(rx_val, rx_unit);
                st.tx_bytes_ = toBytes(tx_val, tx_unit);
            }
        }
    }
}

// ── GetStatus ─────────────────────────────────────────────────────────────

shared::VpnStatus VpnService::getStatus(bool fresh) noexcept {
    const auto run = [fresh](std::vector<std::string> args) {
        return fresh ? spawnArgvCapture(std::move(args), {.timeout_sec = 5}) : runCmd(std::move(args));
    };
    shared::VpnStatus st{};

    // Detect which wg interfaces are up
    std::string ifaces_out = run({"ifconfig", "-g", "wg"});
    if (ifaces_out.empty()) return st;

    // Take the first reported interface
    std::string iface;
    std::istringstream ss(ifaces_out);
    ss >> iface;
    if (iface.empty()) return st;

    std::strncpy(st.interface_, iface.c_str(), sizeof(st.interface_) - 1);
    st.connected_ = 1;

    // Parse endpoint + transfer stats
    std::string wgout = run({"wg", "show", iface});
    parseWgShow(wgout, st);

    // Tunnel IP from ifconfig
    std::string ifout = run({"ifconfig", iface, "inet"});
    std::istringstream ifs(ifout);
    std::string tok;
    while (ifs >> tok) {
        if (tok == "inet") {
            std::string ip;
            if (ifs >> ip)
                std::strncpy(st.ip_address_, ip.c_str(), sizeof(st.ip_address_) - 1);
            break;
        }
    }

    return st;
}

// ── Broadcast ────────────────────────────────────────────────────────────

static void broadcastVpnChanged(const shared::VpnStatus& st) noexcept {
    shared::XBusMessage bcast{};
    bcast.magic_ = shared::XBUS_MAGIC;
    std::strncpy(bcast.service_name_, "com.freebsdx.VPN",
                 sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::VpnOpcode::VpnChanged);
    std::memcpy(bcast.payload_, &st, sizeof(st));
    BroadcastXBusMessage(bcast);
}

// ── Connect ───────────────────────────────────────────────────────────────

static const char* whyNot(int rc) noexcept {
    switch (rc) {
    case -ENOENT:   return "Add a WireGuard configuration first, in Settings > Network.";
    case -ENODEV:   return "It wasn't connected from here.";
    case -EALREADY: return "It is connected already.";
    case -EPERM:    return "Its configuration has commands in it (such as PostUp). FreeBSD-X doesn't run those.";
    case -EFTYPE:   return "Its configuration couldn't be read.";
    case -EAGAIN:   return "The system is busy with something else. Try again in a moment.";
    case -EINVAL:   return "Restart the computer first, to finish the last update.";   // an older xsessiond
    case kBrokerUnreachable: return kNoRootHelper;
    default:        return "Check the configuration and the network, and try again.";
    }
}

// Up or down, by the root daemon; an empty name is the first configuration there is, or
// everything that was connected from here.
static void switchTo(bool up, const char* iface) {
    const std::string name(iface);
    if (!name.empty() && !vpn::ifaceName(name)) return;
    const int rc = runPrivilegedOp(up ? privops::kVpnUp : privops::kVpnDown, name);
    LOG_INFO("VPN: {} {}: {}", up ? "up" : "down", name.empty() ? "(any)" : name, rc);
    if (rc != 0) svc::tellUser("VPN", up ? "The VPN wasn't connected" : "The VPN wasn't disconnected", whyNot(rc));
    broadcastVpnChanged(VpnService::getStatus(true));
}

void VpnService::connectBackground(const char* iface) noexcept { try { switchTo(true, iface); } catch (...) {} }
void VpnService::disconnectBackground(const char* iface) noexcept { try { switchTo(false, iface); } catch (...) {} }

// ── ImportConfig ──────────────────────────────────────────────────────────

std::string VpnService::importConfig(const char* src_path, std::string& iface) noexcept {
    try {
        const std::string src(src_path ? src_path : "");
        if (src.size() < 6 || src.substr(src.size() - 5) != ".conf") return "Choose a WireGuard .conf file.";
        std::ifstream f(src, std::ios::binary);
        std::string text(16385, '\0');
        if (!f) return "That file couldn't be opened.";
        f.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<size_t>(f.gcount()));
        vpn::Conf conf;
        const auto r = vpn::parse(text, conf);
        ::explicit_bzero(text.data(), text.size());
        if (r == vpn::Result::HasCommands) return "It has commands in it (such as PostUp): not added.";
        iface = vpn::nameFrom(src);
        if (r != vpn::Result::Ok || !vpn::ifaceName(iface)) return "That isn't a WireGuard configuration FreeBSD-X can use.";
        std::string arg = iface + "\n" + vpn::write(conf, true);   // only what was understood
        const int rc = arg.size() > 1024 ? -E2BIG : runPrivilegedOp(privops::kVpnImport, arg);
        ::explicit_bzero(arg.data(), arg.size());
        LOG_INFO("VPN: import as {}: {}", iface, rc);
        if (rc == 0) return {};
        if (rc == -E2BIG)  return "It is too long: it has too many servers.";
        if (rc == -EEXIST) return "The system has one named " + iface + " already. Rename the file.";
        return whyNot(rc);
    } catch (...) { return "That file couldn't be added."; }
}

// ── ProcessMessage ────────────────────────────────────────────────────────

bool VpnService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.VPN") != 0) return false;

    using namespace shared;
    XBusMessage response = msg;

    switch (static_cast<VpnOpcode>(msg.opcode_)) {

    case VpnOpcode::GetStatus: {
        VpnStatus st = getStatus();
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case VpnOpcode::Connect: {
        VpnConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.interface_[sizeof(req.interface_) - 1] = '\0';
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        char iface[16];
        std::strncpy(iface, req.interface_, sizeof(iface));
        aside([iface]() { try { connectBackground(iface); } catch (...) {} });
        break;
    }

    case VpnOpcode::Disconnect: {
        VpnConnectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.interface_[sizeof(req.interface_) - 1] = '\0';
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        char iface[16];
        std::strncpy(iface, req.interface_, sizeof(iface));
        aside([iface]() { try { disconnectBackground(iface); } catch (...) {} });
        break;
    }

    case VpnOpcode::ImportConfig: {
        VpnImportRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';

        // Response: failed_=0 and interface_ the name it got; on failure
        // failed_=0xFFFFFFFF and message_ why, in words.
        aside([client, response, path = std::string(req.path_)]() mutable {
            std::string name;
            const std::string why = importConfig(path.c_str(), name);
            VpnImportResult res{};
            res.failed_ = why.empty() ? 0u : 0xFFFFFFFFu;
            std::strncpy(res.interface_, name.c_str(), sizeof(res.interface_) - 1);
            std::strncpy(res.message_, why.c_str(), sizeof(res.message_) - 1);
            std::memcpy(response.payload_, &res, sizeof(res));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        });
        break;
    }

    default:
        return false;
    }

    return true;
}

} // namespace fbx::xserver
