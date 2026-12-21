#pragma once

// The microphone, through the desktop (AudioOpcode::OpenInput): apps get a stream of
// 16-bit samples from the input chosen, the built-in one (/dev/dsp) or a headset's
// (a Bluetooth headset's, while it's connected: bluetooth_audio adds it), without
// opening a device themselves. As outputs: a headset that connects is used, and when
// it goes the built-in one is again; Settings can choose (SetDefaultSource).
//
// Each recording gets its own socket; the samples are converted to the rate and
// channels it asked for. A recording that doesn't keep up loses samples, not the
// others'. A headset's input runs (its voice link open) only while it's recorded.

#include "shared/protocol.h"
#include "xserver/unique_fd.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace fbx::xserver::mic {

// What an input does when it's recorded and when it no longer is: start() opens it
// (false: it couldn't), and its samples come to deliver(); stop() closes it.
struct Source {
    std::string path;                 // "bt:84ac6044106d"
    std::string name;                 // "QCY-T13"
    uint32_t rate = 8000;             // its samples' (deliver's)
    std::function<bool()> start;
    std::function<void()> stop;
};

// A headset's input there now (used, unless one was chosen) / gone (recordings from
// it end: their sockets close).
void addSource(Source s) noexcept;
void removeSource(const std::string& path) noexcept;

// A started source's samples: mono, 16-bit, at `rate`. Any thread.
void deliver(const std::string& path, std::span<const int16_t> mono, uint32_t rate) noexcept;

// An app's OpenInput (the permission was checked by the dispatcher). On Ok, `out`
// is the socket to hand it.
shared::AudioInputReply open(const shared::AudioInputRequest& req, const std::string& app, UniqueFd& out) noexcept;

// The inputs to list (ListSources): the built-in one first, then headsets'.
// is_default: the one recordings come from now; chosen: the user's choice (not
// automatic).
struct Listed { std::string path, name; bool is_default; bool chosen = false; };
[[nodiscard]] std::vector<Listed> inputs() noexcept;

// The input chosen ("" = automatic: the newest headset's, else the built-in one).
void setDefault(const std::string& path) noexcept;
// Called (on whichever thread) when the inputs or the choice change: an input comes or
// goes, or one is chosen. Set once, at start.
void onChanged(std::function<void()> f) noexcept;
[[nodiscard]] std::string defaultPath() noexcept;

// Muted (MicMute): recordings get silence. Blocked (Privacy): every recording ends.
void setMuted(bool muted) noexcept;
void blocked() noexcept;

// A headless run's: the built-in input is silence (the machine's microphone isn't its
// own). Before the first open.
void setSilent() noexcept;

// A headless run's test microphone (FBX_TEST_MIC): the built-in input, called "Test
// Microphone", plays these recordings (raw 16-bit little-endian, 16 kHz mono), the
// next one to each recording opened, at the pace a device gives it, then silence; with
// none left, silence. Only a headless run's: a real desktop never reads its
// microphone from files. After setSilent; none (empty) ends it.
void setTestRecordings(const std::vector<std::string>& paths) noexcept;

// Every recording ended (shutdown).
void stopAll() noexcept;

// Converts mono samples at one rate to another rate and 1 or 2 channels, a block at a
// time, keeping its place between blocks (linear: good enough for speech).
class Resampler {
public:
    Resampler(uint32_t from, uint32_t to, uint32_t channels) noexcept
        : from_(from), to_(to), channels_(channels) {}
    void convert(std::span<const int16_t> in, std::vector<int16_t>& out);
private:
    uint32_t from_, to_, channels_;
    double   pos_{0};         // the next output's place, in input samples, from the block's start
    int16_t  last_{0};        // the previous block's last sample
    bool     primed_{false};
};

}  // namespace fbx::xserver::mic
