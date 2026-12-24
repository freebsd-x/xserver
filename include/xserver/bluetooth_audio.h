#pragma once

// Bluetooth headphones as a sound output. When xblued says a paired audio
// device (headphones, earbuds, a speaker) connected, an A2dpSource streams to it
// over L2CAP (no root needed), and once it plays, AudioService's default output
// moves to it ("bt:AABBCCDDEEFF": it fits AudioDevice's 16-byte path), as a phone or a
// Mac does; when it
// disconnects or the stream ends, back to the output before.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fbx::xserver::bluetoothaudio {

// From xblued's DeviceChanged pushes (any thread).
void deviceChanged(const uint8_t addr[6], uint32_t cod, bool paired, bool connected, const std::string& name);

// For AudioService: is `path` a Bluetooth output, and an fd to write its PCM to
// (a dup: the caller closes it), or -1 if it isn't streaming.
[[nodiscard]] inline bool isBluetoothPath(const std::string& path) { return path.rfind("bt:", 0) == 0; }
[[nodiscard]] int outputFd(const std::string& path);

// A class of device for audio (major class 4: headset, headphones, speaker, …).
[[nodiscard]] inline bool isAudioDevice(uint32_t cod) { return ((cod >> 8) & 0x1F) == 0x04; }

// The outputs playing now: path and the device's name (for the output lists).
struct Playing { std::string path, name; };
[[nodiscard]] std::vector<Playing> playing();

// Its volume (AVRCP): true while the headphones at `path` turn the sound down
// themselves (absolute volume), so AudioService sends them full level; and our
// volume, told to them whenever it changes (AudioService, on any thread).
[[nodiscard]] bool setsOwnVolume(const std::string& path);
void volumeChanged(int percent);

// A headset's voice-recognition button pressed (on its own thread): set once, by main.
void onVoiceButton(std::function<void()> f);
// The listen it began ended: those headsets are told (+BVRA: 0).
void voiceRecognitionOff();

// End every stream (shutdown).
void stopAll();

}  // namespace fbx::xserver::bluetoothaudio
