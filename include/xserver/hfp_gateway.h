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
//
// Then the byte order, once, after a second of speech. Big-endian samples read a byte in
// as little-endian come out nearly right (each high byte with its neighbour's low one),
// so that alone can't tell "a byte in" from "the other order"; the exact reading is the
// smoother of the two by a little (its second differences: 5% at full level, many times
// at a speaking one). The choice is logged with both, as it says which the adapter does.
class SampleAligner {
public:
    // Bytes in, samples out (appended).
    void feed(std::span<const uint8_t> bytes, std::vector<int16_t>& out);
    [[nodiscard]] int offset() const noexcept { return offset_; }   // 0 or 1: bytes dropped, mod 2
    [[nodiscard]] bool bigEndian() const noexcept { return big_; }
    [[nodiscard]] bool orderDecided() const noexcept { return order_decided_; }
private:
    [[nodiscard]] int sampleAt(size_t i, bool big) const noexcept {
        return big ? static_cast<int16_t>(pending_[i] << 8 | pending_[i + 1])
                   : static_cast<int16_t>(pending_[i] | pending_[i + 1] << 8);
    }
    [[nodiscard]] bool shiftWanted() const;
    void judgeOrder();
    std::vector<uint8_t> pending_;   // bytes not given out yet, from a sample's start
    int offset_ = 0;
    bool decided_ = false;
    bool big_ = false;               // the samples' byte order, as read now
    bool order_decided_ = false;
    double own_ = 0, twin_ = 0;      // summed second differences: as read now, and the other order a byte on
    size_t judged_ = 0;              // samples of speech they're summed over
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
