#pragma once
// Between the compositor and xrecord, the program that makes the video of the screen. The
// screen's pictures are in memory both have, in slots; these say what's in them.
#include <cstdint>

namespace fbx::xserver::record {

constexpr uint32_t kSlots = 4;
constexpr uint32_t kSoundFrames = 1024;        // two channels of 16 bits, at once

enum class Kind : uint32_t {
    // To xrecord. Times: CLOCK_MONOTONIC, in microseconds.
    Picture = 1,    // slot, w, h: BGRX, w * 4 bytes a row
    Sound,          // `count` frames in pcm
    Stop,
    // From it.
    Free,           // slot: it may be written to again
    Done,           // the file is whole
    Failed,         // and can't be: no more comes
};

struct Message {
    Kind     kind{};
    uint32_t slot = 0, w = 0, h = 0, count = 0, pad = 0;
    int64_t  us = 0;
    int16_t  pcm[kSoundFrames * 2];
};
constexpr uint32_t kHead = 32;                 // of it, if there's no sound in it
static_assert(sizeof(Message) == kHead + kSoundFrames * 4);

// What's asked for, as xrecord's arguments: the video's size, a slot's bytes, the sounds'
// rate (0: none of any kind), whether descriptor 4 is the microphone, when it starts.
struct Plan { uint32_t w, h, slot_bytes, rate; bool mic; int64_t start_us; };

// Sizes the video can have: even, no larger than 4096 either way, nor than what H.264's
// level 5.2 takes (36,864 blocks of 16 by 16: 4096 by 2304).
struct Size { uint32_t w, h; bool operator==(const Size&) const = default; };
constexpr Size videoSize(uint32_t w, uint32_t h) noexcept {
    constexpr uint32_t kMost = 4096;
    if (w > kMost || h > kMost) {
        if (w >= h) { h = static_cast<uint32_t>(static_cast<uint64_t>(h) * kMost / w); w = kMost; }
        else        { w = static_cast<uint32_t>(static_cast<uint64_t>(w) * kMost / h); h = kMost; }
    }
    const auto even = [](uint32_t v) { return v < 16 ? 16u : v & ~1u; };
    const auto blocks = [&](uint32_t a, uint32_t b) { return ((even(a) + 15) / 16) * ((even(b) + 15) / 16); };
    const uint32_t whole_w = w, whole_h = h;
    for (uint32_t side = w >= h ? w : h; blocks(w, h) > 36'864;) {
        side -= 16;
        w = whole_w >= whole_h ? side : static_cast<uint32_t>(static_cast<uint64_t>(whole_w) * side / whole_h);
        h = whole_w >= whole_h ? static_cast<uint32_t>(static_cast<uint64_t>(whole_h) * side / whole_w) : side;
    }
    return {even(w), even(h)};
}

// Where a picture of one size goes in the video: whole, its shape kept, in the middle.
struct Place { uint32_t x, y, w, h; bool operator==(const Place&) const = default; };
constexpr Place placeIn(Size video, uint32_t w, uint32_t h) noexcept {
    if (w == 0 || h == 0) return {0, 0, video.w, video.h};
    if ((w & ~1u) == video.w && (h & ~1u) == video.h) return {0, 0, video.w, video.h};
    uint64_t pw = video.w, ph = pw * h / w;
    if (ph > video.h) { ph = video.h; pw = ph * w / h; }
    const auto even = [](uint64_t v) { return v < 2 ? 2u : static_cast<uint32_t>(v) & ~1u; };
    const uint32_t ow = even(pw), oh = even(ph);
    return {((video.w - ow) / 2) & ~1u, ((video.h - oh) / 2) & ~1u, ow, oh};
}

}  // namespace fbx::xserver::record
