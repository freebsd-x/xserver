#pragma once

// A headset's microphone, as the phone's side of the Hands-Free Profile: the control
// channel (RFCOMM) is opened when the headset connects and kept, with the AT
// handshake (hfp_ag.h: the service level connection; then its gains, battery and
// voice-recognition button); the voice link (SCO: 8 kHz, 16-bit, mono) is opened only
// while something records, and its samples come to a callback. Its own thread; the
// sockets come from hooks, so tests can play the headset.

#include "xserver/hfp_ag.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace fbx::xserver::hfp {

// The voice link's bytes as 16-bit samples, with the byte they start on found from the
// sound itself: some controllers hand the stream over a byte in (once, for all of it),
// and read the wrong way speech is loud noise. Speech changes little from one sample
// to the next; read a byte off it changes by thousands. Decided on the first stretch
// that isn't silence, and looked at again on each later one (a byte lost on the way
// would move it).
class SampleAligner {
public:
    // Bytes in, samples out (appended).
    void feed(std::span<const uint8_t> bytes, std::vector<int16_t>& out);
    [[nodiscard]] int offset() const noexcept { return offset_; }   // 0 or 1: bytes dropped, mod 2
private:
    [[nodiscard]] bool shiftWanted() const;
    std::vector<uint8_t> pending_;   // bytes not given out yet, from a sample's start
    int offset_ = 0;
    bool decided_ = false;
};

class Gateway {
public:
    struct Hooks {
        std::function<int()> open_control;       // the RFCOMM channel to the headset's Hands-Free service, or -1
        std::function<int()> open_voice;         // a connected SCO socket, or -1
        std::function<void(const Event&)> event; // Connected, VoiceRecognition (its button), Battery, gains
        std::function<void(std::span<const int16_t>)> samples;   // the voice link's, 8 kHz mono
        std::function<void()> voice_failed;      // asked for, and it didn't open (or it closed)
        std::function<void()> ended;             // the control channel closed: the headset's gone
    };
    explicit Gateway(Hooks hooks) : hooks_(std::move(hooks)) {}
    ~Gateway() { stop(); }

    bool start();                     // its thread
    void stop();                      // closes everything, joins
    void wantVoice(bool on);          // the voice link open (recording) or not
    void voiceRecognition(bool on);   // +BVRA to the headset (it shows its state)
    [[nodiscard]] bool connected() const noexcept { return connected_.load(); }

private:
    void run();
    void wake();
    Hooks hooks_;
    std::thread thread_;
    int wake_[2] = {-1, -1};
    std::atomic<bool> running_{false};
    std::atomic<bool> want_voice_{false};
    std::atomic<bool> connected_{false};
    std::mutex out_m_;
    std::string out_;                 // to the headset, from other threads (+BVRA)
};

}  // namespace fbx::xserver::hfp
