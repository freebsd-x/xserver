#pragma once

// Client end of the xblued protocol (xblued_protocol.h), for the compositor's
// BluetoothService and the smoke test. Requests are synchronous with a short
// timeout; pushes that arrive while waiting for a reply are queued and handed
// out by nextPush(), so the caller's event loop can watch fd() and drain them.

#include "xserver/xblued_protocol.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace fbx::xserver::xblued {

struct Message {
    Header hdr{};
    std::vector<uint8_t> payload;
};

class Client {
public:
    // nullptr if the daemon isn't there (or doesn't let us in: Hello caps 0).
    static std::unique_ptr<Client> connect(const std::string& path = "");
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] bool broken() const noexcept { return broken_; }

    // A connection used only for requests can drop pushes instead of queuing
    // them (nobody would ever read them).
    void keepPushes(bool keep) noexcept { keep_pushes_ = keep; if (!keep) pushes_.clear(); }
    [[nodiscard]] int32_t caps() const noexcept { return caps_; }

    // Send a request and wait for its reply (timeout_ms). nullopt: no reply,
    // or the connection broke.
    std::optional<Message> request(Opcode op, std::span<const uint8_t> payload = {}, int timeout_ms = 2000);

    // Read whatever is waiting on fd() without blocking; then hand out pushes
    // one at a time. false from pump(): the daemon closed the connection.
    bool pump();
    std::optional<Message> nextPush();

    // Convenience wrappers.
    std::optional<AdapterInfo> state();
    int32_t setPowered(bool on);
    int32_t startDiscovery();
    int32_t stopDiscovery();
    std::optional<std::vector<DeviceInfo>> devices();
    int32_t forget(const uint8_t addr[6]);
    // Started (0) or why not; the end comes as a PairingDone push.
    int32_t pair(const uint8_t addr[6]);
    int32_t connect(const uint8_t addr[6]);
    int32_t disconnect(const uint8_t addr[6]);

private:
    explicit Client(int fd) : fd_(fd) {}
    bool send(Opcode op, uint32_t serial, std::span<const uint8_t> payload);
    std::optional<Message> receive(int timeout_ms);   // one message, or nullopt
    int32_t simple(Opcode op, std::span<const uint8_t> payload = {});

    int fd_ = -1;
    int32_t caps_ = 0;
    uint32_t serial_ = 1;
    bool broken_ = false;
    bool keep_pushes_ = true;
    std::deque<Message> pushes_;
};

}  // namespace fbx::xserver::xblued
