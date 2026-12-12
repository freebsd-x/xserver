#pragma once
// Which client buffers the compositor is done with, for BufferReleased (protocol.h).
//
// A client draws into its two buffers in turn and names the one it finished in
// FrameReady; the compositor samples that one, without copying it, whenever it
// composites. When a FrameReady switches a surface to its other buffer, the one shown
// before is no longer read by anything drawn from then on, but a frame already given to
// the GPU may still read it: its release waits for that frame to be done. (On a
// compositor that waits for every frame, nothing is ever in flight.)
//
// Only surfaces whose client asked (kReleases) get releases. A resized window's new
// buffers, and a surface's going, drop what was waiting.

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace fbx::xserver {

class BufferReleases {
public:
    struct Release {
        uint32_t surface;
        uint32_t index;   // as buffer_index_ counts: pair count << 1 | buffer
    };

    // The client of this surface waits for releases.
    void want(uint32_t surface) { wanting_.insert(surface); }

    // A FrameReady switched the surface off this buffer (index as above). With a frame
    // in flight, the release waits for frameDone().
    void switchedOff(uint32_t surface, uint32_t index, bool frame_in_flight) {
        if (!wanting_.contains(surface)) return;
        (frame_in_flight ? waiting_ : ready_).push_back({surface, index});
    }

    // Every frame given to the GPU before now is done.
    void frameDone() {
        ready_.insert(ready_.end(), waiting_.begin(), waiting_.end());
        waiting_.clear();
    }

    // The surface's buffers are gone (a new pair, or none): nothing waits for them.
    void drop(uint32_t surface) {
        std::erase_if(waiting_, [surface](const Release& r) { return r.surface == surface; });
        std::erase_if(ready_, [surface](const Release& r) { return r.surface == surface; });
    }

    // The surface is gone.
    void forget(uint32_t surface) {
        drop(surface);
        wanting_.erase(surface);
    }

    // The releases to send now.
    [[nodiscard]] std::vector<Release> take() {
        std::vector<Release> out;
        out.swap(ready_);
        return out;
    }

    [[nodiscard]] size_t waiting() const noexcept { return waiting_.size(); }

private:
    std::unordered_set<uint32_t> wanting_;
    std::vector<Release> waiting_;   // for an in-flight frame
    std::vector<Release> ready_;
};

} // namespace fbx::xserver
