#pragma once

// The one window the Assistant may look at (com.freebsdx.Screenshot ForAssistantWhich and
// ForAssistantCapture): the one the person had before the Assistant, never the desktop's
// own (the lock screen, the sign-in screen, the shell and its prompts, a pop-up) and never
// the Assistant's. What a window is comes from the compositor's own records of it, not
// from what its app says. Which names it and its generation; Capture takes that same one,
// and only while nothing about it has changed. No pixels here: the choice and the checks.
//
// The person's consent is asked by the Assistant, each time, before Capture: the
// compositor doesn't ask, it only makes sure the asker is the Assistant (its binary, by
// the kernel's record of the peer) and limits what may be taken and how often.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver::look {

// What the compositor knows of a window, for the choice.
struct Seen {
    uint32_t id = 0;
    uint32_t born = 0;       // a new one when it's made, only (an id used again is another window)
    uint32_t gen = 0;        // a new one when it's made and when its title changes
    bool app_window = false; // an app's own window: not the shell's, a layer, a sub-surface or a pop-up
    bool shown = false;      // on the workspace in view, not minimised, not a hidden tab
    bool system = false;     // its process is one of the desktop's own (trusted)
    bool asker = false;      // it is the Assistant's (the asker's process, or another Assistant's)
};

[[nodiscard]] inline bool mayLook(const Seen& w) noexcept {
    return w.app_window && w.shown && !w.system && !w.asker;
}

// The windows that had the keyboard, newest last; one focused again moves to the end.
// Each by its id and when it was made, so an id used again by a new window is never
// taken for the one that had it.
class Focus {
public:
    static constexpr size_t kKept = 16;
    struct Had { uint32_t id, born; };
    void note(uint32_t id, uint32_t born) {
        if (!had_.empty() && had_.back().id == id && had_.back().born == born) return;
        std::erase_if(had_, [&](const Had& h) { return h.id == id; });
        had_.push_back({id, born});
        if (had_.size() > kKept) had_.erase(had_.begin());
    }
    void forget(uint32_t id) { std::erase_if(had_, [&](const Had& h) { return h.id == id; }); }
    [[nodiscard]] const std::vector<Had>& had() const noexcept { return had_; }

private:
    std::vector<Had> had_;
};

// The last focused window that may be looked at; none if there's none. (Not the topmost:
// that may be one the person never looked at.)
[[nodiscard]] inline std::optional<Seen> choose(const Focus& focus, const std::function<std::optional<Seen>(uint32_t)>& seen) {
    const auto& had = focus.had();
    for (auto it = had.rbegin(); it != had.rend(); ++it)
        if (const auto w = seen(it->id); w && w->born == it->born && mayLook(*w)) return w;
    return std::nullopt;
}

// One capture at a time, and not more than one a second (each waits for the GPU).
class Pace {
public:
    static constexpr int64_t kGapMs = 1000;
    // May one start at `now_ms`? Then it has.
    [[nodiscard]] bool start(int64_t now_ms) noexcept {
        if (busy_ || (last_ms_ >= 0 && now_ms - last_ms_ < kGapMs)) return false;
        busy_ = true;
        last_ms_ = now_ms;
        return true;
    }
    void done() noexcept { busy_ = false; }

private:
    bool busy_ = false;
    int64_t last_ms_ = -1;
};

// The picture may be read only at a size the screens can show: no larger on either side
// than the largest output's longer side.
[[nodiscard]] inline bool sizeOk(uint32_t w, uint32_t h, uint32_t largest) noexcept {
    return w > 0 && h > 0 && w <= largest && h <= largest;
}

// Whether the window named by Which (its id and generation) may still be captured.
enum class Still { Ok, Gone, Changed, NotAllowed };
[[nodiscard]] inline Still still(const std::optional<Seen>& now, uint32_t gen) noexcept {
    if (!now) return Still::Gone;
    if (now->gen != gen) return Still::Changed;
    return mayLook(*now) ? Still::Ok : Still::NotAllowed;
}

// XRGB8888 rows (`stride` bytes each) made at most `longest` pixels on the longer side,
// each new pixel the average of those it covers; as they are if already small enough.
// The result's rows are out_w * 4 bytes.
[[nodiscard]] inline std::vector<uint8_t> scaledDown(const uint8_t* px, uint32_t w, uint32_t h, size_t stride,
                                                     uint32_t longest, uint32_t& out_w, uint32_t& out_h) {
    out_w = w;
    out_h = h;
    if (w == 0 || h == 0) return {};
    const uint32_t big = std::max(w, h);
    if (big > longest) {
        out_w = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(w) * longest / big));
        out_h = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(h) * longest / big));
    }
    std::vector<uint8_t> out(static_cast<size_t>(out_w) * out_h * 4);
    for (uint32_t y = 0; y < out_h; ++y) {
        const uint32_t y0 = static_cast<uint32_t>(static_cast<uint64_t>(y) * h / out_h);
        const uint32_t y1 = std::max(y0 + 1, static_cast<uint32_t>(static_cast<uint64_t>(y + 1) * h / out_h));
        for (uint32_t x = 0; x < out_w; ++x) {
            const uint32_t x0 = static_cast<uint32_t>(static_cast<uint64_t>(x) * w / out_w);
            const uint32_t x1 = std::max(x0 + 1, static_cast<uint32_t>(static_cast<uint64_t>(x + 1) * w / out_w));
            uint64_t sum[4] = {0, 0, 0, 0};
            for (uint32_t sy = y0; sy < y1; ++sy) {
                const uint8_t* row = px + static_cast<size_t>(sy) * stride;
                for (uint32_t sx = x0; sx < x1; ++sx)
                    for (int c = 0; c < 4; ++c) sum[c] += row[static_cast<size_t>(sx) * 4 + c];
            }
            const uint64_t n = static_cast<uint64_t>(y1 - y0) * (x1 - x0);
            uint8_t* to = &out[(static_cast<size_t>(y) * out_w + x) * 4];
            for (int c = 0; c < 4; ++c) to[c] = static_cast<uint8_t>((sum[c] + n / 2) / n);
        }
    }
    return out;
}

// A window's title as the log has it: what an app wrote, so its control characters are
// escaped (it can't start a line of its own), and kept short.
[[nodiscard]] inline std::string logged(const std::string& title) {
    std::string out;
    for (size_t i = 0; i < title.size(); ++i) {
        const char c = title[i];
        const auto u = static_cast<unsigned char>(c);
        if (out.size() >= 120 && (u & 0xC0) != 0x80) { out += "…"; break; }   // (not in a character)
        // Marks that turn text around or break a line (U+200E/F, U+2028/9, U+202A–E,
        // U+2066–9): a title could make the line read as something else.
        if (u == 0xE2 && i + 2 < title.size()) {
            const auto b = static_cast<unsigned char>(title[i + 1]), d = static_cast<unsigned char>(title[i + 2]);
            const bool mark = (b == 0x80 && (d == 0x8E || d == 0x8F || (d >= 0xA8 && d <= 0xAE))) || (b == 0x81 && d >= 0xA6 && d <= 0xA9);
            if (mark) {
                char m[16];
                std::snprintf(m, sizeof(m), "\\u{%04X}", (static_cast<unsigned>(u & 0x0F) << 12) | (static_cast<unsigned>(b & 0x3F) << 6) | (d & 0x3F));
                out += m;
                i += 2;
                continue;
            }
        }
        if (u < 0x20 || u == 0x7F) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\x%02X", u);
            out += b;
        } else {
            out += c;
        }
    }
    return out;
}

}  // namespace fbx::xserver::look
