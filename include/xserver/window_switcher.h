#pragma once

// Alt+Tab: goes through the open windows, the one used last first, for as long as Alt is
// held. Nothing comes to the front until it's let go. Header-only, unit-tested.

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace fbx::xserver {

class WindowSwitcher {
public:
    [[nodiscard]] bool on() const noexcept { return !ids_.empty(); }

    // One on (or back). `ids`: the windows now, the one used last first; `in_front`: the
    // first of them is what's being looked at, so it starts at the one before that.
    uint32_t step(int by, const std::vector<uint32_t>& ids, bool in_front) {
        if (!on()) {
            ids_ = ids;
            if (!on()) return 0;
            at_ = in_front ? 0 : (by > 0 ? ids_.size() - 1 : 0);
        } else {
            keep(ids);
            if (!on()) return 0;
        }
        const auto n = static_cast<int64_t>(ids_.size());
        at_ = static_cast<size_t>(((static_cast<int64_t>(at_) + by) % n + n) % n);
        return ids_[at_];
    }
    // Alt let go: the one to bring to the front (0: none).
    uint32_t end(const std::vector<uint32_t>& ids) {
        if (on()) keep(ids);
        const uint32_t id = on() ? ids_[at_] : 0;
        cancel();
        return id;
    }
    void cancel() noexcept { ids_.clear(); at_ = 0; }

private:
    // Without those closed meanwhile, in the order they're shown in.
    void keep(const std::vector<uint32_t>& ids) {
        const uint32_t here = ids_[at_];
        std::erase_if(ids_, [&](uint32_t id) { return std::find(ids.begin(), ids.end(), id) == ids.end(); });
        const auto it = std::find(ids_.begin(), ids_.end(), here);
        at_ = it != ids_.end() ? static_cast<size_t>(it - ids_.begin()) : ids_.empty() ? 0 : std::min(at_, ids_.size() - 1);
    }
    std::vector<uint32_t> ids_;
    size_t at_{0};
};

}  // namespace fbx::xserver
