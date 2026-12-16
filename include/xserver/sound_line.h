#pragma once
// Sounds from different places, each in pieces that come when they come, on one line of
// time: what's missing is silence, what's there at once is added up. Two channels.
// Header-only, unit-tested.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace fbx::xserver::record {

class SoundLine {
public:
    explicit SoundLine(uint32_t rate, int64_t start_us, size_t sources = 2) : rate_(rate), start_(start_us), next_(sources, -1) {}

    // `us`: when the last of it was heard.
    void add(size_t source, int64_t us, std::span<const int16_t> pcm) {
        const auto frames = static_cast<int64_t>(pcm.size() / 2);
        if (source >= next_.size() || frames == 0) return;
        const int64_t by_clock = frameAt(us) - frames;
        int64_t& at = next_[source];
        // Right after the last piece, though the clock says a little before or after;
        // if it's far off there was a pause, or the sound card isn't as fast as it says.
        if (at < 0 || std::llabs(by_clock - at) > rate_ / 8) at = by_clock;
        const int64_t from = std::max(at, taken_);
        if (at + frames > from) {
            const auto need = static_cast<size_t>((at + frames - taken_) * 2);
            if (need > rate_ * 2ull * kMostSeconds) { at += frames; return; }        // (nobody takes it)
            if (line_.size() < need) line_.resize(need, 0);
            for (int64_t f = from; f < at + frames; ++f)
                for (size_t c = 0; c < 2; ++c)
                    line_[static_cast<size_t>((f - taken_) * 2) + c] += pcm[static_cast<size_t>((f - at) * 2) + c];
        }
        at += frames;
    }

    // The next `frames`, if that much time is over by `us`. Anything later for it is lost.
    bool take(int64_t us, std::span<int16_t> out) {
        const auto frames = static_cast<int64_t>(out.size() / 2);
        if (frameAt(us) < taken_ + frames) return false;
        for (size_t i = 0; i < out.size(); ++i) out[i] = i < line_.size() ? static_cast<int16_t>(std::clamp(line_[i], -32768, 32767)) : int16_t{0};
        line_.erase(line_.begin(), line_.begin() + static_cast<std::ptrdiff_t>(std::min(out.size(), line_.size())));
        taken_ += frames;
        return true;
    }
    [[nodiscard]] int64_t taken() const noexcept { return taken_; }

private:
    static constexpr int64_t kMostSeconds = 10;
    [[nodiscard]] int64_t frameAt(int64_t us) const noexcept { return (us - start_) * rate_ / 1'000'000; }
    int64_t rate_, start_, taken_ = 0;
    std::vector<int64_t> next_;
    std::vector<int32_t> line_;
};

}  // namespace fbx::xserver::record
