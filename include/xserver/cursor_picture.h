#pragma once
// A pointer of a program's own: its picture, made to fit what the graphics card shows as the
// pointer (64 x 64 pixels, all there is for it). Made by the Wayland bridge, and passed on in a
// memory file with "com.freebsdx.Input" op 3: kOwnPicture, then where it points in the picture.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace fbx::xserver::cursorpicture {

inline constexpr uint32_t kOwnPicture = 36;      // (after the cursor-shape protocol's, and 35: none)
inline constexpr uint32_t kSide = 64;
using Pixels = std::array<uint32_t, kSide * kSide>;   // ARGB, the colours times their alpha

struct Picture {
    Pixels  pixels{};
    int32_t hot_x = 0, hot_y = 0;
};

// `from`: w x h pixels, a row every `stride` of them. Shown at shown_w x shown_h of the screen's
// pixels, smaller if there's no room for that. `hot`: in the picture, as parts of its size.
inline Picture fitted(const uint32_t* from, int32_t w, int32_t h, int32_t stride, double shown_w, double shown_h, double hot_x, double hot_y) {
    Picture out;
    if (!from || w <= 0 || h <= 0 || !(shown_w > 0) || !(shown_h > 0)) return out;
    const double less = std::min(1.0, kSide / std::max(shown_w, shown_h));
    const int to_w = std::clamp(static_cast<int>(std::lround(shown_w * less)), 1, static_cast<int>(kSide));
    const int to_h = std::clamp(static_cast<int>(std::lround(shown_h * less)), 1, static_cast<int>(kSide));
    for (int y = 0; y < to_h; ++y)
        for (int x = 0; x < to_w; ++x) {
            // The mean of what's under this pixel.
            const double x0 = double(x) * w / to_w, x1 = double(x + 1) * w / to_w, y0 = double(y) * h / to_h, y1 = double(y + 1) * h / to_h;
            double sum[4]{}, all = 0;
            for (int sy = static_cast<int>(y0); sy < h && sy < y1; ++sy)
                for (int sx = static_cast<int>(x0); sx < w && sx < x1; ++sx) {
                    const double part = (std::min<double>(x1, sx + 1) - std::max<double>(x0, sx)) * (std::min<double>(y1, sy + 1) - std::max<double>(y0, sy));
                    if (part <= 0) continue;
                    const uint32_t p = from[static_cast<int64_t>(sy) * stride + sx];
                    for (int c = 0; c < 4; ++c) sum[c] += part * ((p >> (8 * c)) & 0xFF);
                    all += part;
                }
            uint32_t p = 0;
            for (int c = 0; c < 4 && all > 0; ++c) p |= static_cast<uint32_t>(std::lround(sum[c] / all)) << (8 * c);
            out.pixels[static_cast<size_t>(y) * kSide + static_cast<size_t>(x)] = p;
        }
    out.hot_x = std::clamp(static_cast<int32_t>(hot_x * to_w), 0, to_w - 1);
    out.hot_y = std::clamp(static_cast<int32_t>(hot_y * to_h), 0, to_h - 1);
    return out;
}

}  // namespace fbx::xserver::cursorpicture
