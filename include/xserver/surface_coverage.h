#pragma once

// Where a surface that's mostly see-through shows anything. The shell covers the whole
// screen, over every window, and is empty but for its bars: drawn by a CPU, blending that
// nothing cost more than all the rest of a frame.

#include "xserver/scene_damage.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace fbx::xserver {

class SurfaceCoverage {
public:
    static constexpr int32_t kTile = 32;
    // More pieces than this: simpler to draw it whole.
    static constexpr size_t kMaxRects = 64;

    // A surface of this size, all of it to be looked at (unless it's the size it was).
    void resize(int32_t w, int32_t h) {
        if (w == w_ && h == h_) return;
        w_ = w;
        h_ = h;
        cols_ = (w + kTile - 1) / kTile;
        rows_ = (h + kTile - 1) / kTile;
        shows_.assign(static_cast<size_t>(cols_) * static_cast<size_t>(rows_), 1);
        merge();
    }
    [[nodiscard]] int32_t width() const noexcept { return w_; }
    [[nodiscard]] int32_t height() const noexcept { return h_; }

    // The whole tiles r touches: what update() has to see for a change in r.
    [[nodiscard]] PixelRect tiles(const PixelRect& r) const noexcept {
        const PixelRect c = r.clipped(w_, h_);
        if (c.empty()) return {};
        const auto up = [](int32_t v) { return (v + kTile - 1) / kTile * kTile; };
        return PixelRect{c.x0 / kTile * kTile, c.y0 / kTile * kTile, up(c.x1), up(c.y1)}.clipped(w_, h_);
    }

    // The surface's pixels (alpha in the top byte) in r, which is whole tiles; `stride`
    // pixels to a line, the first at r's corner.
    void update(const PixelRect& r, const uint32_t* pixels, size_t stride) {
        if (r.empty()) return;
        for (int32_t ty = r.y0 / kTile; ty * kTile < r.y1; ++ty)
            for (int32_t tx = r.x0 / kTile; tx * kTile < r.x1; ++tx) {
                const int32_t x0 = tx * kTile, x1 = std::min(x0 + kTile, r.x1);
                const int32_t y1 = std::min((ty + 1) * kTile, r.y1);
                uint32_t any = 0;
                for (int32_t y = ty * kTile; y < y1 && !(any >> 24); ++y) {
                    const uint32_t* line = pixels + static_cast<size_t>(y - r.y0) * stride;
                    for (int32_t x = x0; x < x1; ++x) any |= line[x - r.x0];
                }
                shows_[static_cast<size_t>(ty) * static_cast<size_t>(cols_) + static_cast<size_t>(tx)] = any >> 24 != 0;
            }
        merge();
    }

    // All that shows anything, in pieces that don't overlap.
    [[nodiscard]] const std::vector<PixelRect>& rects() const noexcept { return rects_; }

private:
    void merge() {
        rects_.clear();
        for (int32_t ty = 0; ty < rows_; ++ty)
            for (int32_t tx = 0; tx < cols_;) {
                const uint8_t* row = &shows_[static_cast<size_t>(ty) * static_cast<size_t>(cols_)];
                if (!row[tx]) { ++tx; continue; }
                int32_t end = tx;
                while (end < cols_ && row[end]) ++end;
                const PixelRect r = PixelRect{tx * kTile, ty * kTile, end * kTile, (ty + 1) * kTile}.clipped(w_, h_);
                tx = end;
                // Below one just as wide: taller, not another.
                const auto above = std::ranges::find_if(rects_, [&](const PixelRect& a) {
                    return a.y1 == r.y0 && a.x0 == r.x0 && a.x1 == r.x1; });
                if (above != rects_.end()) above->y1 = r.y1;
                else rects_.push_back(r);
            }
        if (rects_.size() > kMaxRects) rects_.assign(1, {0, 0, w_, h_});
    }

    int32_t w_{0}, h_{0}, cols_{0}, rows_{0};
    std::vector<uint8_t> shows_;
    std::vector<PixelRect> rects_;
};

}  // namespace fbx::xserver
