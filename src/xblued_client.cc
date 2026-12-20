#include "xserver/xblued_client.h"

#include <sys/socket.h>
#include <sys/un.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace fbx::xserver::xblued {

std::unique_ptr<Client> Client::connect(const std::string& path_in) {
    std::string path = path_in;
    if (path.empty()) {
        const char* env = std::getenv(kSocketPathEnv);
        path = (env && env[0]) ? env : kDefaultSocketPath;
    }
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return nullptr;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) { ::close(fd); return nullptr; }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { ::close(fd); return nullptr; }

    std::unique_ptr<Client> c(new Client(fd));
    auto w = c->request(Opcode::Hello);
    if (!w || w->hdr.kind != static_cast<uint16_t>(Reply::Welcome) || w->hdr.result <= 0) return nullptr;
    c->caps_ = w->hdr.result;
    return c;
}

Client::~Client() {
    if (fd_ >= 0) ::close(fd_);
}

bool Client::send(Opcode op, uint32_t serial, std::span<const uint8_t> payload) {
    std::vector<uint8_t> buf(sizeof(Header) + payload.size());
    Header h{kMagic, kVersion, static_cast<uint16_t>(op), serial, 0, static_cast<uint32_t>(payload.size())};
    std::memcpy(buf.data(), &h, sizeof(h));
    if (!payload.empty()) std::memcpy(buf.data() + sizeof(h), payload.data(), payload.size());
    if (::send(fd_, buf.data(), buf.size(), MSG_NOSIGNAL | MSG_EOR) != static_cast<ssize_t>(buf.size())) {
        broken_ = true;
        return false;
    }
    return true;
}

std::optional<Message> Client::receive(int timeout_ms) {
    pollfd p{fd_, POLLIN, 0};
    const int r = ::poll(&p, 1, timeout_ms);
    if (r <= 0) return std::nullopt;
    uint8_t buf[kMaxMessage];
    const ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
    if (n <= 0) { broken_ = true; return std::nullopt; }
    if (static_cast<size_t>(n) < sizeof(Header)) return std::nullopt;
    Message m;
    std::memcpy(&m.hdr, buf, sizeof(Header));
    if (m.hdr.magic != kMagic || sizeof(Header) + m.hdr.len != static_cast<size_t>(n)) return std::nullopt;
    m.payload.assign(buf + sizeof(Header), buf + n);
    return m;
}

std::optional<Message> Client::request(Opcode op, std::span<const uint8_t> payload, int timeout_ms) {
    if (broken_) return std::nullopt;
    const uint32_t serial = serial_++;
    if (serial_ == kPushSerial) serial_ = 1;
    if (!send(op, serial, payload)) return std::nullopt;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) return std::nullopt;
        auto m = receive(static_cast<int>(left));
        if (!m) { if (broken_) return std::nullopt; continue; }
        if (m->hdr.serial == kPushSerial) { if (keep_pushes_) pushes_.push_back(std::move(*m)); continue; }
        if (m->hdr.serial == serial) return m;
        // A reply to an earlier request that timed out: drop it.
    }
}

bool Client::pump() {
    while (!broken_) {
        auto m = receive(0);
        if (!m) break;
        if (m->hdr.serial == kPushSerial && keep_pushes_) pushes_.push_back(std::move(*m));
    }
    return !broken_;
}

std::optional<Message> Client::nextPush() {
    if (pushes_.empty()) return std::nullopt;
    Message m = std::move(pushes_.front());
    pushes_.pop_front();
    return m;
}

int32_t Client::simple(Opcode op, std::span<const uint8_t> payload) {
    auto r = request(op, payload);
    if (!r) return -EIO;
    return r->hdr.result;
}

std::optional<AdapterInfo> Client::state() {
    auto r = request(Opcode::GetState);
    if (!r || r->hdr.kind != static_cast<uint16_t>(Reply::State) || r->payload.size() != sizeof(AdapterInfo))
        return std::nullopt;
    AdapterInfo a{};
    std::memcpy(&a, r->payload.data(), sizeof(a));
    return a;
}

int32_t Client::setPowered(bool on) {
    const uint8_t b = on ? 1 : 0;
    return simple(Opcode::SetPowered, std::span<const uint8_t>(&b, 1));
}
int32_t Client::startDiscovery() { return simple(Opcode::StartDiscovery); }
int32_t Client::stopDiscovery() { return simple(Opcode::StopDiscovery); }

std::optional<std::vector<DeviceInfo>> Client::devices() {
    auto r = request(Opcode::ListDevices);
    if (!r || r->hdr.kind != static_cast<uint16_t>(Reply::Devices) || r->hdr.result < 0 ||
        r->payload.size() != static_cast<size_t>(r->hdr.result) * sizeof(DeviceInfo))
        return std::nullopt;
    std::vector<DeviceInfo> out(static_cast<size_t>(r->hdr.result));
    if (!out.empty()) std::memcpy(out.data(), r->payload.data(), r->payload.size());
    return out;
}

int32_t Client::forget(const uint8_t addr[6]) {
    return simple(Opcode::Forget, std::span<const uint8_t>(addr, 6));
}

int32_t Client::pair(const uint8_t addr[6]) {
    return simple(Opcode::Pair, std::span<const uint8_t>(addr, 6));
}

int32_t Client::connect(const uint8_t addr[6]) {
    return simple(Opcode::Connect, std::span<const uint8_t>(addr, 6));
}

int32_t Client::disconnect(const uint8_t addr[6]) {
    return simple(Opcode::Disconnect, std::span<const uint8_t>(addr, 6));
}

}  // namespace fbx::xserver::xblued
