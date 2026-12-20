#include "xserver/bluetooth_audio.h"

#define L2CAP_SOCKET_CHECKED
#include "xserver/a2dp_source.h"
#include "xserver/audio_service.h"
#include "xserver/hci.h"

#include <bluetooth.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace fbx::xserver::bluetoothaudio {

namespace {

struct Sink {
    hci::BdAddr addr;
    std::string name;
    std::shared_ptr<A2dpSource> source;
    bool playing = false;
};
std::mutex g_mutex;
std::map<std::string, Sink> g_sinks;          // by path

std::string pathOf(const hci::BdAddr& a) {
    std::string p = "bt:";
    for (char c : a.str()) if (c != ':') p += c;
    return p;
}

// An L2CAP channel to the sink's AVDTP PSM. Blocking: it runs on the stream's own
// thread. (The link's authentication is xblued's: it answers the key request.)
int openChannel(const hci::BdAddr& a) {
    const int s = ::socket(PF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BLUETOOTH_PROTO_L2CAP);
    if (s < 0) return -1;
    sockaddr_l2cap l{};
    l.l2cap_len = sizeof(l);
    l.l2cap_family = AF_BLUETOOTH;
    l.l2cap_bdaddr_type = BDADDR_BREDR;
    if (::bind(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) != 0) { ::close(s); return -1; }
    l.l2cap_psm = htole16(avdtp::kPsm);
    std::memcpy(&l.l2cap_bdaddr, a.b.data(), 6);
    if (::connect(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) != 0) {
        std::cout << "[BluetoothAudio] " << a.str() << ": no channel (" << std::strerror(errno) << ")\n";
        ::close(s);
        return -1;
    }
    return s;
}

size_t outgoingMtu(int fd) {
    uint16_t mtu = 0;
    socklen_t len = sizeof(mtu);
    if (::getsockopt(fd, SOL_L2CAP, SO_L2CAP_OMTU, &mtu, &len) != 0 || mtu < 64) return 672;
    return mtu;
}

// Stop and drop a sink off the lock and off its own thread (stop() joins it).
void retire(std::shared_ptr<A2dpSource> src) {
    if (!src) return;
    std::thread([src = std::move(src)] { src->stop(); }).detach();
}

void start(const hci::BdAddr& a, const std::string& name) {
    const std::string path = pathOf(a);
    std::lock_guard lk(g_mutex);
    if (g_sinks.contains(path)) return;
    auto src = std::make_shared<A2dpSource>(A2dpSource::Hooks{
        [a] { return openChannel(a); },
        outgoingMtu,
        [path](A2dpSource::State s, const std::string& why) {
            std::cout << "[BluetoothAudio] " << path << ": " << why << "\n";
            // (AudioService is called off our lock: its mix thread holds its own
            // lock when it asks outputFd(), which takes ours.)
            std::shared_ptr<A2dpSource> gone;
            bool began = false;
            {
                std::lock_guard lk2(g_mutex);
                auto it = g_sinks.find(path);
                if (it == g_sinks.end()) return;
                if (s == A2dpSource::State::Streaming && !it->second.playing) {
                    it->second.playing = true;
                    began = true;
                } else if (s == A2dpSource::State::Ended) {
                    gone = std::move(it->second.source);
                    g_sinks.erase(it);
                }
            }
            if (began) AudioService::getInstance().useSink(path);
            if (gone) {
                AudioService::getInstance().sinkGone(path);
                retire(std::move(gone));
            }
        },
    });
    g_sinks[path] = Sink{a, name.empty() ? a.str() : name, src, false};
    std::cout << "[BluetoothAudio] " << path << ": starting\n";
    if (!src->start(AudioService::getInstance().sampleRate())) {
        g_sinks.erase(path);
        std::cout << "[BluetoothAudio] " << path << ": can't start\n";
    }
}

void stop(const hci::BdAddr& a) {
    const std::string path = pathOf(a);
    std::shared_ptr<A2dpSource> src;
    {
        std::lock_guard lk(g_mutex);
        auto it = g_sinks.find(path);
        if (it == g_sinks.end()) return;
        src = std::move(it->second.source);
        g_sinks.erase(it);
    }
    AudioService::getInstance().sinkGone(path);
    retire(std::move(src));
}

}  // namespace

void deviceChanged(const uint8_t addr[6], uint32_t cod, bool paired, bool connected, const std::string& name) {
    hci::BdAddr a;
    std::memcpy(a.b.data(), addr, 6);
    if (connected && paired && isAudioDevice(cod)) start(a, name);
    else if (!connected) stop(a);
}

int outputFd(const std::string& path) {
    std::lock_guard lk(g_mutex);
    const auto it = g_sinks.find(path);
    if (it == g_sinks.end() || !it->second.playing || !it->second.source) return -1;
    const int fd = it->second.source->pcmFd();
    return fd >= 0 ? ::fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
}

std::vector<Playing> playing() {
    std::lock_guard lk(g_mutex);
    std::vector<Playing> out;
    for (const auto& [path, s] : g_sinks) if (s.playing) out.push_back({path, s.name});
    return out;
}

void stopAll() {
    std::map<std::string, Sink> all;
    {
        std::lock_guard lk(g_mutex);
        all.swap(g_sinks);
    }
    for (auto& [path, s] : all) if (s.source) s.source->stop();
}

}  // namespace fbx::xserver::bluetoothaudio
