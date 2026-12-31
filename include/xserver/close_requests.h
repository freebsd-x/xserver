#pragma once
// Closing a window whose app asks to be asked first (kAsksToClose, protocol/core.h):
// the close button and Super+Q send it CloseRequested instead, and it closes the
// window itself when it's ready (after "Save changes?", say). It answers each
// request at once; one that hasn't answered when the user closes again three
// seconds or more later is taken to hang and is closed anyway.

#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>

namespace fbx::xserver {

class CloseRequests {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kForceAfter{3};
    enum class Do { Close, Ask };

    // The window's app asks to be asked (said at SurfaceCreated).
    void asks(uint32_t id) { asks_.insert(id); unanswered_.erase(id); }
    // It's one to ask, and it isn't hanging as far as is known.
    [[nodiscard]] bool wouldAsk(uint32_t id) const { return asks_.contains(id) && !unanswered_.contains(id); }
    // The window is gone (or its id reused): nothing of it is kept.
    void forget(uint32_t id) { asks_.erase(id); unanswered_.erase(id); }
    // Its app answered a request.
    void answered(uint32_t id) { unanswered_.erase(id); }

    // The user closes window id: close it, or ask its app to. A request that is
    // still unanswered kForceAfter on is the app hanging: then it is closed.
    [[nodiscard]] Do onClose(uint32_t id, Clock::time_point now) {
        if (!asks_.contains(id)) return Do::Close;
        auto it = unanswered_.find(id);
        if (it == unanswered_.end()) { unanswered_[id] = now; return Do::Ask; }
        if (now - it->second >= kForceAfter) return Do::Close;
        return Do::Ask;   // (the first request's time is kept: clicks don't extend it)
    }

    // Those to wait for before the desktop ends, the oldest first: not one that hasn't
    // answered for kForceAfter.
    [[nodiscard]] std::vector<uint32_t> waiting(Clock::time_point now) const {
        std::vector<uint32_t> ids;
        for (const uint32_t id : asks_) {
            const auto it = unanswered_.find(id);
            if (it == unanswered_.end() || now - it->second < kForceAfter) ids.push_back(id);
        }
        std::sort(ids.begin(), ids.end());
        return ids;
    }

private:
    std::unordered_set<uint32_t> asks_;
    std::unordered_map<uint32_t, Clock::time_point> unanswered_;
};

}  // namespace fbx::xserver
