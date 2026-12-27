#pragma once

// What changed on the screen since the last frame. Each frame, everything about to be
// drawn is listed and compared with the list before: what differs is where it was and
// where it is now. So nothing has to say that it moved, only that its content changed.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fbx::xserver {

struct PixelRect {
    int32_t x0{0}, y0{0}, x1{0}, y1{0};   // x1, y1: one past the last pixel

    [[nodiscard]] bool empty() const noexcept { return x1 <= x0 || y1 <= y0; }
    [[nodiscard]] int64_t area() const noexcept {
        return empty() ? 0 : static_cast<int64_t>(x1 - x0) * (y1 - y0);
    }
    [[nodiscard]] bool intersects(const PixelRect& o) const noexcept {
        return x0 < o.x1 && o.x0 < x1 && y0 < o.y1 && o.y0 < y1;
    }
    [[nodiscard]] PixelRect united(const PixelRect& o) const noexcept {
        if (empty()) return o;
        if (o.empty()) return *this;
        return {std::min(x0, o.x0), std::min(y0, o.y0), std::max(x1, o.x1), std::max(y1, o.y1)};
    }
    [[nodiscard]] PixelRect clipped(int32_t w, int32_t h) const noexcept {
        return {std::clamp(x0, 0, w), std::clamp(y0, 0, h), std::clamp(x1, 0, w), std::clamp(y1, 0, h)};
    }
    bool operator==(const PixelRect&) const = default;
};

// A few rectangles that don't overlap.
class DamageRegion {
public:
    static constexpr size_t kMax = 4;

    void clear() noexcept { rects_.clear(); }
    [[nodiscard]] bool empty() const noexcept { return rects_.empty(); }
    [[nodiscard]] const std::vector<PixelRect>& rects() const noexcept { return rects_; }

    void add(PixelRect r) {
        if (r.empty()) return;
        // One that overlaps, or that costs little more as one with it, joins it (and the
        // result may then meet others).
        for (size_t i = 0; i < rects_.size();) {
            const PixelRect u = r.united(rects_[i]);
            if (r.intersects(rects_[i]) || u.area() <= r.area() + rects_[i].area() + 4096) {
                r = u;
                rects_.erase(rects_.begin() + static_cast<std::ptrdiff_t>(i));
                i = 0;
            } else {
                ++i;
            }
        }
        if (rects_.size() == kMax) {
            // Too many: with the one it grows least.
            size_t best = 0;
            int64_t least = INT64_MAX;
            for (size_t i = 0; i < rects_.size(); ++i)
                if (const int64_t grown = r.united(rects_[i]).area() - rects_[i].area(); grown < least) {
                    least = grown;
                    best = i;
                }
            r = r.united(rects_[best]);
            rects_.erase(rects_.begin() + static_cast<std::ptrdiff_t>(best));
            add(r);
            return;
        }
        rects_.push_back(r);
    }

private:
    std::vector<PixelRect> rects_;
};

// One thing drawn: a window with its frame.
struct SceneItem {
    uint32_t id{0};
    float x{0}, y{0}, w{0}, h{0};   // its content, as drawn
    float opacity{1.0f};
    bool focused{false};            // (its frame is brighter)
    uint32_t buttons{0};            // how its title bar's buttons look
    bool drawn{true};               // has something to show
    uint32_t geometry[4]{};         // where its frame goes, if not around its content
    std::string title;
    PixelRect bounds;               // all it may touch, frame and shadow included
    PixelRect content;              // where its content changed (empty: it didn't)
    std::vector<PixelRect> parts;   // and which parts of that did, if known

    [[nodiscard]] bool looksLike(const SceneItem& o) const noexcept {
        return x == o.x && y == o.y && w == o.w && h == o.h && opacity == o.opacity && focused == o.focused &&
               buttons == o.buttons && drawn == o.drawn && std::equal(geometry, geometry + 4, o.geometry) && title == o.title &&
               bounds == o.bounds;
    }
};

class SceneTracker {
public:
    // Draw everything next time.
    void reset() noexcept { known_ = false; }

    // The new frame's things, bottom first. Returns what must be drawn again, on a
    // width x height screen.
    [[nodiscard]] DamageRegion update(std::vector<SceneItem> now, int32_t width, int32_t height) {
        DamageRegion out;
        const PixelRect all{0, 0, width, height};
        const auto add = [&](const PixelRect& r) { out.add(r.clipped(width, height)); };
        std::unordered_map<uint32_t, size_t> was;
        for (size_t i = 0; i < before_.size(); ++i) was[before_[i].id] = i;
        size_t last = 0;
        for (const SceneItem& n : now) {
            if (!known_) break;
            const auto it = was.find(n.id);
            if (it == was.end()) { add(n.bounds); continue; }
            const SceneItem& o = before_[it->second];
            // Another order: rare, and what it shows can be anything.
            if (it->second < last) known_ = false;
            last = it->second;
            if (n.looksLike(o) && !n.parts.empty()) for (const PixelRect& p : n.parts) add(p);
            else if (n.looksLike(o)) add(n.content);
            else { add(o.bounds); add(n.bounds); }
            was.erase(it);
        }
        if (known_)
            for (const auto& [id, i] : was) add(before_[i].bounds);
        if (!known_) {
            out.clear();
            out.add(all);
        }
        before_ = std::move(now);
        known_ = true;
        return out;
    }

private:
    std::vector<SceneItem> before_;
    bool known_{false};
};

} // namespace fbx::xserver
