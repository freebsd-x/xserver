#pragma once

// An A2DP stream to one sink (headphones, earbuds, a speaker): sets it up over
// AVDTP (discover, capabilities, configure SBC, open, start), then encodes what
// is written to pcmFd() and sends it. Its own thread; the sockets come from
// `open_channel` (an L2CAP connection to the sink's AVDTP PSM in the desktop, a
// socketpair in the test), so nothing here needs root.
//
// pcmFd() takes 16-bit stereo at the rate given to start(), as AudioService
// writes a sound card; if the sink plays another rate, it's resampled.

#include "xserver/avdtp.h"
#include "xserver/sbc.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace fbx::xserver {

class A2dpSource {
public:
    enum class State { Starting, Streaming, Paused, Ended };
    struct Hooks {
        std::function<int()> open_channel;              // a new channel, or -1
        std::function<size_t(int fd)> mtu;              // the channel's outgoing MTU
        std::function<void(State, const std::string&)> changed;   // (on the stream's thread)
    };

    explicit A2dpSource(Hooks h) : hooks_(std::move(h)) {}
    ~A2dpSource() { stop(); }
    A2dpSource(const A2dpSource&) = delete;
    A2dpSource& operator=(const A2dpSource&) = delete;

    // Start setting up (returns at once). The PCM end exists from now: what's
    // written before the stream runs is dropped. false: no socket for it.
    bool start(uint32_t pcm_rate);
    // Write end for PCM (non-blocking, no SIGPIPE): AudioService's output fd.
    [[nodiscard]] int pcmFd() const { return pcm_write_; }
    // Suspend and close the stream, end the thread. Safe to call twice.
    void stop();

    [[nodiscard]] State state() const { return state_.load(); }
    [[nodiscard]] sbc::Config config() const { std::lock_guard lk(m_); return config_; }

private:
    void run();
    bool setUp();
    void stream();
    std::optional<std::vector<uint8_t>> ask(const avdtp::Packet& cmd);
    // A command from the sink: answered; false if it ends the stream.
    bool answer(const avdtp::Header& h);
    void set(State s, const std::string& why);

    Hooks hooks_;
    mutable std::mutex m_;
    sbc::Config config_;
    std::atomic<State> state_{State::Ended};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
    int sig_ = -1, media_ = -1;
    int pcm_read_ = -1, pcm_write_ = -1;
    int wake_read_ = -1, wake_write_ = -1;    // stop() → the thread
    uint32_t pcm_rate_ = 44100;
    uint8_t label_ = 0;
    uint8_t remote_seid_ = 0;
    size_t mtu_ = 672;
};

}  // namespace fbx::xserver
