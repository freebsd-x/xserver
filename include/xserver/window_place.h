#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

// Where a window opens: where its app's last one was, moved back into view if the
// screen has changed, and beside one that's already there instead of over it.
// Pure, so it can be tested without a compositor. Logical pixels throughout.
namespace fbx::xserver::place {

struct Place {
    float x = 0, y = 0, w = 0, h = 0;   // (maximized: what it goes back to)
    bool  maximized = false;
    bool operator==(const Place&) const = default;
};

struct Screen { float x = 0, w = 0, h = 0; };

inline constexpr float kTop = 28.0f;        // the title bar is above a window's y
inline constexpr float kMinW = 240.0f, kMinH = 160.0f;
inline constexpr float kStep = 30.0f;       // a window beside another one

inline std::string format(const Place& p) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%ld %ld %ld %ld %d", std::lround(p.x), std::lround(p.y),
                  std::lround(p.w), std::lround(p.h), p.maximized ? 1 : 0);
    return buf;
}

// Nothing for what isn't a place (the file can be edited by hand).
inline std::optional<Place> parse(const std::string& s) {
    long x = 0, y = 0, w = 0, h = 0;
    int m = 0, end = 0;
    if (std::sscanf(s.c_str(), "%6ld %6ld %6ld %6ld %1d%n", &x, &y, &w, &h, &m, &end) != 5 ||
        static_cast<size_t>(end) != s.size() || w <= 0 || h <= 0 || w > 16384 || h > 16384)
        return std::nullopt;
    return Place{static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), static_cast<float>(h), m != 0};
}

// The screen a place is on, by the window's middle; `otherwise` if that one is gone.
inline size_t screenOf(const Place& p, const std::vector<Screen>& screens, size_t otherwise) {
    const float middle = p.x + p.w * 0.5f;
    for (size_t i = 0; i < screens.size(); ++i)
        if (middle >= screens[i].x && middle < screens[i].x + screens[i].w) return i;
    return otherwise;
}

// `p`, all of it on `s` and no bigger than it.
inline Place fit(Place p, const Screen& s) {
    const float room_h = std::max(kMinH, s.h - kTop);
    p.w = std::clamp(p.w, std::min(kMinW, s.w), std::max(std::min(kMinW, s.w), s.w));
    p.h = std::clamp(p.h, kMinH, room_h);
    p.x = std::clamp(p.x, s.x, s.x + std::max(0.0f, s.w - p.w));
    p.y = std::clamp(p.y, kTop, kTop + std::max(0.0f, s.h - kTop - p.h));
    return p;
}

// `p`, moved down and right until it's over none of `taken` exactly. Past the corner
// it starts again at the other one; with no room to move at all it stays.
inline Place beside(Place p, const std::vector<Place>& taken, const Screen& s) {
    const auto covered = [&](const Place& q) {
        return std::any_of(taken.begin(), taken.end(), [&](const Place& t) {
            return std::fabs(t.x - q.x) < kStep * 0.5f && std::fabs(t.y - q.y) < kStep * 0.5f;
        });
    };
    const Place wanted = p;
    for (size_t i = 0; i <= taken.size() && covered(p); ++i) {
        Place next = p;
        next.x += kStep;
        next.y += kStep;
        if (next.x + next.w > s.x + s.w) next.x = s.x + std::fmod(std::max(0.0f, next.x - s.x), kStep);
        if (next.y + next.h > s.h) next.y = kTop + std::fmod(std::max(0.0f, next.y - kTop), kStep);
        p = fit(next, s);
    }
    return covered(p) ? wanted : p;
}

}  // namespace fbx::xserver::place
