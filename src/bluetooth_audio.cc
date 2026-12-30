#include "xserver/aside.h"
#include "xserver/bluetooth_audio.h"

#define L2CAP_SOCKET_CHECKED
#include "xserver/a2dp_source.h"
#include "xserver/audio_service.h"
#include "xserver/avrcp.h"
#include "xserver/hci.h"
#include "xserver/hfp_ag.h"
#include "xserver/hfp_gateway.h"
#include "xserver/media_player_service.h"
#include "xserver/mic_input.h"
#include "xserver/xblued_protocol.h"

#include <system_error>
#include <bluetooth.h>
#include <sdp.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <atomic>
#include <map>
#include <set>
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

// Headsets' microphones (hfp_gateway.h): the control channel kept while connected; the
// input in mic_input's list once its handshake is done.
std::mutex g_hf_mutex;
std::map<std::string, std::shared_ptr<hfp::Gateway>> g_gateways;   // by path
std::set<std::string> g_listening;    // headsets whose button began the Assistant's listen
std::function<void()> g_voice_button;

// Their remote control channels (AVRCP, for the volume), while they play.
struct RemoteLink {
    std::mutex m;                    // remote and sending
    avrcp::Remote remote;
    int fd = -1;
    std::atomic<bool> own_volume{false};
    std::atomic<bool> stopping{false};
    std::thread thread;
};
std::mutex g_remote_mutex;
std::map<std::string, std::shared_ptr<RemoteLink>> g_remotes;   // by path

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

// The headset's Hands-Free service's RFCOMM channel (SDP), connected; -1 if it has
// none (headphones without a microphone) or it won't answer.
int openHandsFree(const hci::BdAddr& a) {
    bdaddr_t remote, any{};
    std::memcpy(&remote, a.b.data(), 6);
    void* sdp = sdp_open(&any, &remote);
    if (!sdp || sdp_error(sdp)) {
        if (sdp) sdp_close(sdp);
        return -1;
    }
    uint16_t uuid = SDP_SERVICE_CLASS_HANDSFREE;
    uint32_t attr = SDP_ATTR_RANGE(SDP_ATTR_PROTOCOL_DESCRIPTOR_LIST, SDP_ATTR_PROTOCOL_DESCRIPTOR_LIST);
    uint8_t buf[512];
    sdp_attr_t val{0, 0, sizeof(buf), buf};
    int channel = 0;
    if (sdp_search(sdp, 1, &uuid, 1, &attr, 1, &val) == 0)
        channel = hfp::rfcommChannel(buf, val.vlen);   // (its RFCOMM entry)
    sdp_close(sdp);
    if (channel < 1 || channel > 30) {
        std::cout << "[BluetoothAudio] " << a.str() << ": no hands-free service (no microphone)\n";
        return -1;
    }
    const int s = ::socket(PF_BLUETOOTH, SOCK_STREAM | SOCK_CLOEXEC, BLUETOOTH_PROTO_RFCOMM);
    if (s < 0) return -1;
    sockaddr_rfcomm r{};
    r.rfcomm_len = sizeof(r);
    r.rfcomm_family = AF_BLUETOOTH;
    if (::bind(s, reinterpret_cast<sockaddr*>(&r), sizeof(r)) != 0) { ::close(s); return -1; }
    std::memcpy(&r.rfcomm_bdaddr, a.b.data(), 6);
    r.rfcomm_channel = static_cast<uint8_t>(channel);
    if (::connect(s, reinterpret_cast<sockaddr*>(&r), sizeof(r)) != 0) {
        std::cout << "[BluetoothAudio] " << a.str() << ": no hands-free channel (" << std::strerror(errno) << ")\n";
        ::close(s);
        return -1;
    }
    return s;
}

// Its voice link (SCO). (The kernel's voice sockets are wired to the adapter by xblued.)
int openVoice(const hci::BdAddr& a) {
    const int s = ::socket(PF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BLUETOOTH_PROTO_SCO);
    if (s < 0) return -1;
    sockaddr_sco sa{};
    sa.sco_len = sizeof(sa);
    sa.sco_family = AF_BLUETOOTH;
    if (::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) { ::close(s); return -1; }
    std::memcpy(&sa.sco_bdaddr, a.b.data(), 6);
    if (::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        std::cout << "[BluetoothAudio] " << a.str() << ": no voice link (" << std::strerror(errno) << ")\n";
        ::close(s);
        return -1;
    }
    return s;
}

// The remote control channel (AVCTP), connected; -1 if it won't.
int openControl(const hci::BdAddr& a) {
    const int s = ::socket(PF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BLUETOOTH_PROTO_L2CAP);
    if (s < 0) return -1;
    sockaddr_l2cap l{};
    l.l2cap_len = sizeof(l);
    l.l2cap_family = AF_BLUETOOTH;
    l.l2cap_bdaddr_type = BDADDR_BREDR;
    if (::bind(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) != 0) { ::close(s); return -1; }
    l.l2cap_psm = htole16(avrcp::kPsm);
    std::memcpy(&l.l2cap_bdaddr, a.b.data(), 6);
    if (::connect(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) != 0) {
        std::cout << "[BluetoothAudio] " << a.str() << ": no remote control channel (" << std::strerror(errno) << ")\n";
        ::close(s);
        return -1;
    }
    return s;
}

void sendAll(RemoteLink& link, const std::vector<avrcp::Packet>& out) {
    for (const auto& p : out)
        if (link.fd >= 0) (void)::send(link.fd, p.data(), p.size(), MSG_NOSIGNAL);
}

// Its volume and keys, on the link's own thread, while it plays.
void runRemote(const std::shared_ptr<RemoteLink>& link, hci::BdAddr a, std::string path) {
    const int fd = openControl(a);
    if (fd < 0) return;
    {
        std::lock_guard l(link->m);
        if (link->stopping) { ::close(fd); return; }
        link->fd = fd;
        (void)link->remote.setVolume(AudioService::getInstance().masterVolume());   // (ours, its first)
        sendAll(*link, {link->remote.start()});
    }
    uint8_t buf[1024];
    while (!link->stopping) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 500) <= 0) continue;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        std::vector<avrcp::Event> events;
        {
            std::lock_guard l(link->m);
            sendAll(*link, link->remote.feed({buf, static_cast<size_t>(n)}));
            events = link->remote.takeEvents();
        }
        for (const auto& e : events) {
            auto& audio = AudioService::getInstance();
            if (e.kind == avrcp::Event::AbsoluteVolume) {
                std::cout << "[BluetoothAudio] " << path << ": "
                          << (e.value ? "it took our volume and sets its own (absolute volume)" : "no absolute volume: turned down here") << "\n";
                link->own_volume = e.value != 0;
            } else if (e.kind == avrcp::Event::Volume) {
                std::cout << "[BluetoothAudio] " << path << ": its volume " << e.value << "%\n";
                audio.setMasterVolume(e.value);
            } else if (e.kind == avrcp::Event::Key) {
                // (With absolute volume its notification says the volume: the keys are
                // only for one without.)
                if ((e.value == avrcp::kOpVolumeUp || e.value == avrcp::kOpVolumeDown) && !link->own_volume)
                    audio.adjustVolume(e.value == avrcp::kOpVolumeUp ? 5 : -5);
                else if (const int k = avrcp::playerKey(e.value); k == 4) MediaPlayerService::pause();
                else if (k >= 0) MediaPlayerService::broadcastMediaKey(static_cast<uint32_t>(k));
                std::cout << "[BluetoothAudio] " << path << ": its key 0x" << std::hex << e.value << std::dec << "\n";
            }
        }
    }
    std::lock_guard l(link->m);
    link->own_volume = false;
    link->fd = -1;
    ::close(fd);
}

void startRemote(const hci::BdAddr& a) {
    const std::string path = pathOf(a);
    std::lock_guard lk(g_remote_mutex);
    if (g_remotes.contains(path)) return;
    auto link = std::make_shared<RemoteLink>();
    try {
        link->thread = std::thread(runRemote, link, a, path);
    } catch (const std::system_error& e) {
        std::cerr << "[BluetoothAudio] " << path << ": without its keys and volume: " << e.what() << "\n";
        return;
    }
    g_remotes[path] = std::move(link);
}

void stopRemote(const std::string& path) {
    std::shared_ptr<RemoteLink> link;
    {
        std::lock_guard lk(g_remote_mutex);
        auto it = g_remotes.find(path);
        if (it == g_remotes.end()) return;
        link = std::move(it->second);
        g_remotes.erase(it);
    }
    link->stopping = true;
    link->own_volume = false;
    {
        std::lock_guard l(link->m);
        if (link->fd >= 0) ::shutdown(link->fd, SHUT_RDWR);
    }
    // (Joined off the caller: its connect may take a while to give up.)
    aside([link] { if (link->thread.joinable()) link->thread.join(); });
}

// A gateway's stop() joins its thread: never on that thread, nor under a lock.
void retireGateway(std::shared_ptr<hfp::Gateway> gw) {
    if (!gw) return;
    aside([gw = std::move(gw)] { gw->stop(); });
}

void startHandsFree(const hci::BdAddr& a, const std::string& name) {
    const std::string path = pathOf(a);
    const std::string shown = name.empty() ? a.str() : name;
    std::lock_guard lk(g_hf_mutex);
    if (g_gateways.contains(path)) return;
    auto gw = std::make_shared<hfp::Gateway>(hfp::Gateway::Hooks{
        [a] { return openHandsFree(a); },
        [a] { return openVoice(a); },
        [path, shown](const hfp::Event& e) {
            if (e.kind == hfp::Event::Connected) {
                // Its microphone among the inputs, the voice link opened while recorded.
                std::weak_ptr<hfp::Gateway> weak;
                {
                    std::lock_guard l(g_hf_mutex);
                    if (auto it = g_gateways.find(path); it != g_gateways.end()) weak = it->second;
                }
                mic::addSource({path, shown, 8000,
                                [weak] { if (auto g = weak.lock()) { g->wantVoice(true); return true; } return false; },
                                [weak] { if (auto g = weak.lock()) g->wantVoice(false); }});
            } else if (e.kind == hfp::Event::VoiceRecognition) {
                std::cout << "[BluetoothAudio] " << path << ": its button (voice recognition " << (e.value ? "on" : "off") << ")\n";
                std::function<void()> button;
                {
                    std::lock_guard l(g_hf_mutex);
                    if (e.value) { g_listening.insert(path); button = g_voice_button; }
                    else g_listening.erase(path);
                }
                if (button) button();   // (the Assistant, listening; off: its listen ends by itself)
            } else if (e.kind == hfp::Event::Battery) {
                std::cout << "[BluetoothAudio] " << path << ": battery " << e.value << "%\n";
            }
        },
        [path](std::span<const int16_t> s) { mic::deliver(path, s, 8000); },
        [path, shown] {
            // The voice link didn't open or dropped: its recordings end (the source
            // stays: a recording opened again tries again).
            std::cout << "[BluetoothAudio] " << path << ": voice link ended\n";
            mic::removeSource(path);
            std::weak_ptr<hfp::Gateway> weak;
            {
                std::lock_guard l(g_hf_mutex);
                if (auto it = g_gateways.find(path); it != g_gateways.end()) weak = it->second;
            }
            if (auto g = weak.lock(); g && g->connected())
                mic::addSource({path, shown, 8000,
                                [weak] { if (auto g2 = weak.lock()) { g2->wantVoice(true); return true; } return false; },
                                [weak] { if (auto g2 = weak.lock()) g2->wantVoice(false); }});
        },
        [path] {
            std::cout << "[BluetoothAudio] " << path << ": hands-free closed\n";
            mic::removeSource(path);
            std::shared_ptr<hfp::Gateway> gone;
            {
                std::lock_guard l(g_hf_mutex);
                if (auto it = g_gateways.find(path); it != g_gateways.end()) { gone = std::move(it->second); g_gateways.erase(it); }
            }
            retireGateway(std::move(gone));
        },
    });
    g_gateways[path] = gw;
    if (!gw->start()) g_gateways.erase(path);
}

void stopHandsFree(const hci::BdAddr& a) {
    const std::string path = pathOf(a);
    std::shared_ptr<hfp::Gateway> gw;
    {
        std::lock_guard lk(g_hf_mutex);
        g_listening.erase(path);
        auto it = g_gateways.find(path);
        if (it == g_gateways.end()) return;
        gw = std::move(it->second);
        g_gateways.erase(it);
    }
    mic::removeSource(path);
    retireGateway(std::move(gw));
}

// Stop and drop a sink off the lock and off its own thread (stop() joins it).
void retire(std::shared_ptr<A2dpSource> src) {
    if (!src) return;
    aside([src = std::move(src)] { src->stop(); });
}

void start(const hci::BdAddr& a, const std::string& name) {
    const std::string path = pathOf(a);
    std::lock_guard lk(g_mutex);
    if (g_sinks.contains(path)) return;
    auto src = std::make_shared<A2dpSource>(A2dpSource::Hooks{
        [a] { return openChannel(a); },
        outgoingMtu,
        [path, a](A2dpSource::State s, const std::string& why) {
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
            if (began) {
                AudioService::getInstance().useSink(path);
                startRemote(a);
            }
            if (gone) {
                stopRemote(path);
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
    stopRemote(path);
    AudioService::getInstance().sinkGone(path);
    retire(std::move(src));
}

}  // namespace

// Whether this desktop's xblued is the computer's own: a test points XBLUED_SOCK at a
// made-up one (or at none), and its made-up earbuds must never be called over the
// computer's real radio (someone may be wearing theirs).
static bool realRadio() {
    static const bool real = [] {
        const char* e = std::getenv(xblued::kSocketPathEnv);
        return !e || !e[0] || std::strcmp(e, xblued::kDefaultSocketPath) == 0;
    }();
    return real;
}

void deviceChanged(const uint8_t addr[6], uint32_t cod, bool paired, bool connected, const std::string& name) {
    hci::BdAddr a;
    std::memcpy(a.b.data(), addr, 6);
    if (connected && paired && isAudioDevice(cod) && !realRadio()) {
        std::cout << "[BluetoothAudio] " << a.str() << ": not called (not the computer's own xblued)\n";
        return;
    }
    if (connected && paired && isAudioDevice(cod)) {
        start(a, name);
        startHandsFree(a, name);
    } else if (!connected) {
        stop(a);
        stopHandsFree(a);
    }
}

bool setsOwnVolume(const std::string& path) {
    std::lock_guard lk(g_remote_mutex);
    const auto it = g_remotes.find(path);
    return it != g_remotes.end() && it->second->own_volume;
}

void volumeChanged(int percent) {
    std::vector<std::shared_ptr<RemoteLink>> links;
    {
        std::lock_guard lk(g_remote_mutex);
        for (const auto& [path, link] : g_remotes) links.push_back(link);
    }
    for (auto& link : links) {
        std::lock_guard l(link->m);
        sendAll(*link, link->remote.setVolume(percent));
    }
}

void onVoiceButton(std::function<void()> f) {
    std::lock_guard lk(g_hf_mutex);
    g_voice_button = std::move(f);
}

void voiceRecognitionOff() {
    std::vector<std::shared_ptr<hfp::Gateway>> told;
    {
        std::lock_guard lk(g_hf_mutex);
        for (const auto& path : g_listening)
            if (auto it = g_gateways.find(path); it != g_gateways.end()) told.push_back(it->second);
        g_listening.clear();
    }
    for (auto& gw : told) gw->voiceRecognition(false);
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
    std::vector<std::string> remotes;
    {
        std::lock_guard lk(g_remote_mutex);
        for (const auto& [path, link] : g_remotes) remotes.push_back(path);
    }
    for (const auto& path : remotes) stopRemote(path);
    std::map<std::string, std::shared_ptr<hfp::Gateway>> gateways;
    {
        std::lock_guard lk(g_hf_mutex);
        gateways.swap(g_gateways);
    }
    for (auto& [path, gw] : gateways) { mic::removeSource(path); gw->stop(); }
    std::map<std::string, Sink> all;
    {
        std::lock_guard lk(g_mutex);
        all.swap(g_sinks);
    }
    for (auto& [path, s] : all) if (s.source) s.source->stop();
}

}  // namespace fbx::xserver::bluetoothaudio
