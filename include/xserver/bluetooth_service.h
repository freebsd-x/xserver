#pragma once

#include "shared/protocol.h"
#include <memory>
#include <optional>
#include <vector>
#include <string>
#include <mutex>
#include <atomic>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Bluetooth — adapter management and device discovery/pairing.
// Through xblued (FreeBSD-X's Bluetooth daemon) when it's installed; otherwise
// (and for pairing/connecting until xblued has them) FreeBSD's hccontrol(8),
// hcsecd(8) and bthidd(8) tools.
//
// Scan runs hccontrol inquiry in a background thread; discovered devices
// are broadcast as DeviceFound messages. Known/paired devices are
// enumerated from `hccontrol read_stored_link_key` and `bthidcontrol list`.
class BluetoothService {
public:
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // The adapter itself, for airplane mode (through xblued; it may take a moment). Nothing:
    // there's no adapter, or no xblued.
    static std::optional<bool> isOn() noexcept;
    static bool setOn(bool on) noexcept;

private:
    // Through xblued when it's installed; false = use the legacy CLI path.
    static bool processWithXblued(const std::shared_ptr<IpcSocket>& client,
                                  const shared::XBusMessage& msg) noexcept;
    // CLI helpers (popen-based, same pattern as PrintService)
    static std::string runCmd(std::vector<std::string> args) noexcept;
    static bool adapterPresent() noexcept;
    static bool adapterEnabled() noexcept;
    static void setEnabled(bool on) noexcept;

    static shared::BluetoothState getState() noexcept;
    static std::vector<shared::BluetoothDevice> listDevices() noexcept;

    // Background inquiry: spawns hccontrol inquiry, parses results,
    // broadcasts DeviceFound for each discovered device.
    static void runScan() noexcept;

    static std::atomic<bool> scanning_;   // set by the detached runScan() thread
    static std::vector<shared::BluetoothDevice> known_devices_;
    // Guards known_devices_ (mutated by runScan(), read by listDevices()).
    static std::mutex devices_mutex_;
};

} // namespace fbx::xserver
