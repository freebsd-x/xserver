#pragma once
// The file of one sound output, which may be pulled out while it plays (USB headphones, HDMI) and
// come back. Its writes failed from then on, unheard, and one that was missing when first wanted
// was never tried again: no sound till the desktop was started again.

#include <cerrno>
#include <chrono>
#include <optional>
#include <sys/types.h>

namespace fbx::xserver::audio {

class OutputFile {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kAgain{2};    // a missing one is looked for this often

    int  fd = -1;
    bool owned = true;             // closed by who has this; false: by who opened it

    // Its file, or -1 while there's none. `open` gives one, or -1.
    template <class Open>
    int get(Clock::time_point now, Open&& open) {
        if (fd >= 0 || (tried_ && now - *tried_ < kAgain)) return fd;
        tried_ = now;
        fd = open();
        owned = true;
        return fd;
    }

    // Whether what write() returned says that the output is gone. (A full one says EAGAIN.)
    static bool isGone(ssize_t written, int error) noexcept { return written < 0 && error != EAGAIN && error != EINTR; }

private:
    std::optional<Clock::time_point> tried_;
};

}  // namespace fbx::xserver::audio
