#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

// Mono Audio, as the mixer applies it to each block before the device: both ears
// get both channels, and the balance (0 = left only, 50 = even, 100 = right only)
// turns one side down, never the other up.
namespace fbx::xserver {

inline void monoMix(int32_t* interleaved, size_t frames, uint32_t balance) noexcept {
    const int64_t b = std::min(balance, 100u);
    const int64_t left = std::min<int64_t>(100 - b, 50), right = std::min<int64_t>(b, 50);   // of 50
    for (size_t i = 0; i < frames; ++i) {
        const int64_t sum = static_cast<int64_t>(interleaved[2 * i]) + interleaved[2 * i + 1];
        interleaved[2 * i]     = static_cast<int32_t>(sum * left / 100);
        interleaved[2 * i + 1] = static_cast<int32_t>(sum * right / 100);
    }
}

}  // namespace fbx::xserver
