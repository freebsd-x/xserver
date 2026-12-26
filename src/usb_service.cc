#include "xserver/aside.h"
#include "xserver/usb_service.h"
#include "xserver/usb_list.h"
#include "xserver/async_shell.h"
#include "xserver/geom_parse.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "shared/logger.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/sysctl.h>

namespace fbx::xserver {

void BroadcastXBusMessage(const shared::XBusMessage&);

namespace {

// Full enumeration: `usbconfig list` for the device set, then one
// dump_device_desc per device for vid/pid/class/manufacturer. posix_spawn, not
// popen (popen deadlocks in this threaded compositor — see async_shell.h).
std::vector<usb::UsbInfo> enumerate() {
    auto devs = usb::parseList(spawnArgvCapture({"usbconfig", "list"}));
    if (devs.empty()) {
        // usbconfig sees nothing without read access to /dev/usb/* (root:
        // operator); fall back to devinfo, which any user can read — devices
        // with a driver attached, named by the driver's %desc.
        devs = usb::parseDevinfo(spawnArgvCapture({"devinfo", "-v"}));
        for (auto& u : devs) {
            size_t i = u.driver.find_first_of("0123456789");
            if (i == std::string::npos) continue;
            std::string oid = "dev." + u.driver.substr(0, i) + "." + u.driver.substr(i) + ".%desc";
            char desc[256] = {};
            size_t len = sizeof(desc) - 1;
            if (::sysctlbyname(oid.c_str(), desc, &len, nullptr, 0) == 0) u.product = usb::descProduct(desc);
            if (u.product.empty()) u.product = u.driver;
        }
        return devs;
    }
    for (auto& u : devs) {
        usb::parseDeviceDesc(spawnArgvCapture({"usbconfig", "-d", "ugen" + std::to_string(u.bus) + "." +
                                                std::to_string(u.addr), "dump_device_desc"}), u);
    }
    return devs;
}

// A USB stick's size: the GEOM disk whose serial (ident) is the device's.
uint32_t capacityMb(const usb::UsbInfo& u) {
    if (u.cls != "MSC" || u.serial.empty()) return 0;
    for (const auto& d : geom::parseDisks(spawnArgvCapture({"geom", "disk", "list"})))
        if (d.ident == u.serial) return static_cast<uint32_t>(d.bytes >> 20);
    return 0;
}

uint32_t devId(const usb::UsbInfo& u) noexcept { return (u.bus << 8) | u.addr; }

// UsbDevice.type_ vocabulary ("storage"/"hid"/"audio"/"hub"/"other").
const char* typeFor(const std::string& cls) noexcept {
    if (cls == "MSC") return "storage";
    if (cls == "HID") return "hid";
    if (cls == "AUD") return "audio";
    if (cls == "HUB") return "hub";
    return "other";
}

void reply(std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& req,
           const char* service, uint32_t opcode, const void* page, size_t len) {
    shared::XBusMessage r{};
    r.transaction_id_ = req.transaction_id_;
    std::strncpy(r.service_name_, service, sizeof(r.service_name_) - 1);
    r.opcode_ = opcode;
    std::memcpy(r.payload_, page, len);
    client->sendMessage({reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
}

// Has the root daemon unmount the drive and switch it off (usb_eject.h). "" when done,
// else why not. Writing what is left to the drive can take a while.
const char* ejectDevice(uint32_t bus, uint32_t addr) {
    const std::string arg = std::to_string(bus) + "." + std::to_string(addr);
    const int rc = runPrivilegedOp(privops::kUsbEject, arg);
    LOG_INFO("UsbService: eject {}: {}", arg, rc);
    switch (rc) {
    case 0: return "";
    case -EBUSY:  return "Something on the drive is still in use. Close it and try again.";
    case -EAGAIN: return "The system is busy with something else. Try again in a moment.";
    case -EPERM:  return "This drive is part of the system, so it can't be ejected.";
    case -ENODEV: return "There is no drive to eject there any more.";
    case -EINVAL: return "Restart the computer first, to finish the last update.";   // an older xsessiond
    case kBrokerUnreachable: return "The system service (xsessiond) isn't running.";
    default: return "The drive couldn't be ejected. Don't pull it out yet.";
    }
}

void eject(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, const char* service, uint32_t id) {
    aside([msg, client, service, id]() mutable {
        const char* why = ejectDevice(id >> 8, id & 0xff);
        const int rc = *why == '\0' ? 0 : -1;
        shared::UsbEjectResult res{};
        res.ok_ = rc == 0 ? 1u : 0u;
        std::strncpy(res.message_, why, sizeof(res.message_) - 1);
        reply(client, msg, service, msg.opcode_, &res, sizeof(res));
        if (rc != 0) return;
        shared::XBusMessage b{};
        std::strncpy(b.service_name_, "com.freebsdx.UsbDevice", sizeof(b.service_name_) - 1);
        b.opcode_ = static_cast<uint32_t>(shared::UsbDeviceOpcode::DeviceChanged);
        BroadcastXBusMessage(b);
    });
}

}  // namespace

std::string UsbService::ejectDisk(const std::string& disk) {
    std::string serial;
    for (const auto& d : geom::parseDisks(spawnArgvCapture({"geom", "disk", "list"})))
        if (d.name == disk) serial = d.ident;
    if (!serial.empty())
        for (const auto& u : enumerate())
            if (u.cls == "MSC" && u.serial == serial) return ejectDevice(u.bus, u.addr);
    return "Only USB drives can be ejected.";
}

// ─── com.freebsdx.Usb (one device/page) ─────────────────────────────────────────
void UsbService::handleMessage(const shared::XBusMessage& msg,
                               std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::UsbOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListDevices: {
        uint32_t page = 0; std::memcpy(&page, msg.payload_, sizeof(page));
        auto devs = enumerate();

        shared::UsbDevicePage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(devs.size());
        if (page < devs.size()) {
            const usb::UsbInfo& u = devs[page];
            std::strncpy(pg.device_.name_, u.product.c_str(), sizeof(pg.device_.name_) - 1);
            std::strncpy(pg.device_.type_, typeFor(u.cls),    sizeof(pg.device_.type_) - 1);
            pg.device_.capacity_mb_ = capacityMb(u);
            pg.device_.addr_        = devId(u);
            pg.count_ = 1;
        }
        pg.has_more_ = (page + 1 < devs.size()) ? 1u : 0u;
        reply(client, msg, "com.freebsdx.Usb", static_cast<uint32_t>(O::ListDevices), &pg, sizeof(pg));
        break;
    }
    case O::Eject: {
        shared::UsbEjectRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        eject(msg, client, "com.freebsdx.Usb", req.addr_);
        break;
    }
    default: break;
    }
}

// ─── com.freebsdx.UsbDevices (three entries/page) ────────────────────────────────
void UsbDevicesService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::UsbDevOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListDevices: {
        uint32_t page = 0; std::memcpy(&page, msg.payload_, sizeof(page));
        auto devs = enumerate();

        shared::UsbDevPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(devs.size());
        uint32_t start = page * 3, n = 0;
        for (; n < 3 && start + n < devs.size(); ++n) {
            const usb::UsbInfo& u = devs[start + n];
            shared::UsbDevEntry& e = pg.entries_[n];
            std::strncpy(e.name_,  u.product.c_str(), sizeof(e.name_) - 1);
            std::strncpy(e.class_, u.cls.c_str(),     sizeof(e.class_) - 1);
            e.vid_  = u.vid;
            e.pid_  = u.pid;
            e.port_ = devId(u);
        }
        pg.count_    = n;
        pg.has_more_ = (start + n < devs.size()) ? 1u : 0u;
        reply(client, msg, "com.freebsdx.UsbDevices", static_cast<uint32_t>(O::ListDevices), &pg, sizeof(pg));
        break;
    }
    case O::Rescan:
        // No persistent state to refresh — each ListDevices re-enumerates. Ack.
        reply(client, msg, "com.freebsdx.UsbDevices", static_cast<uint32_t>(O::Rescan), "", 1);
        break;
    default: break;
    }
}

// ─── com.freebsdx.UsbDevice (one detail page/device) ─────────────────────────────
void UsbDeviceService::handleMessage(const shared::XBusMessage& msg,
                                     std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::UsbDeviceOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListDevices: {
        uint32_t page = 0; std::memcpy(&page, msg.payload_, sizeof(page));
        auto devs = enumerate();

        shared::UsbDeviceDetailPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(devs.size());
        if (page < devs.size()) {
            const usb::UsbInfo& u = devs[page];
            pg.valid_      = 1;
            pg.device_id_  = devId(u);
            pg.vendor_id_  = u.vid;
            pg.product_id_ = u.pid;
            pg.class_      = u.device_class;
            pg.ejectable_  = (u.cls == "MSC") ? 1u : 0u;
            std::strncpy(pg.product_,      u.product.c_str(),      sizeof(pg.product_) - 1);
            std::strncpy(pg.manufacturer_, u.manufacturer.c_str(), sizeof(pg.manufacturer_) - 1);
        }
        pg.has_more_ = (page + 1 < devs.size()) ? 1u : 0u;
        reply(client, msg, "com.freebsdx.UsbDevice", static_cast<uint32_t>(O::ListDevices), &pg, sizeof(pg));
        break;
    }
    case O::Eject: {
        shared::UsbDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        eject(msg, client, "com.freebsdx.UsbDevice", req.device_id_);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
