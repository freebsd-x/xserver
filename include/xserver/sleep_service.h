#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace fbx::xserver {

// Putting the machine to sleep (kernel/xdrm docs/sleep.md). Every reason
// (the power menu now; lid, idle and low battery later) goes through now():
//
//   1. lock, unless at the greeter (no desktop to hide there);
//   2. wait until a frame has been shown that is locked or dark, so waking
//      never shows the desktop for a moment (at most 2 s: a stuck lock
//      screen mustn't keep a laptop awake in a bag);
//   3. ask for the suspend (xsessiond as root; a fake in headless runs).
//
// The work happens on its own thread: the compositor keeps drawing, which
// is what step 2 waits for.
class SleepService {
public:
    struct Hooks {
        std::function<bool()> at_greeter;
        std::function<void()> lock;
        std::function<void()> redraw;            // a frame soon, please
        // How many frames have been shown while locked or dark; and whether
        // the last one shown was.
        std::function<uint64_t()> secure_frames;
        std::function<bool()> secure_now;
        // The suspend itself: 0, or a negative errno.
        std::function<int()> suspend;
        uint32_t wait_ms = 2000;
        // Whether the suspend really happened is told by the clocks (see
        // sleep_check.h): wall and monotonic, in ms. And the kernel's messages,
        // for why not. Empty: the real ones. real() false: suspend() only
        // pretends (a headless run), so there's nothing to check.
        std::function<std::pair<int64_t, int64_t>()> clocks;
        std::function<std::string()> kernel_log;
        std::function<bool()> real;
    };
    static void init(Hooks hooks) noexcept;

    // Starts going to sleep; false if a sleep is already on its way.
    static bool now(const char* reason) noexcept;

    // Waits for the sleep now() started to have been asked for (tests).
    static void join() noexcept;

    // Coming back to the screen after a suspend was asked for, once; nullopt if
    // none was. The VT return says "Woke from sleep" by it, or that it didn't.
    struct Wake {
        long seconds = 0;     // since it was asked for (wall clock)
        bool slept = true;    // false: the kernel refused (or nothing happened)
        long asleep = 0;      // seconds really asleep
        std::string why;      // slept false: what the kernel said, if anything
    };
    static std::optional<Wake> takeWake() noexcept;
};

}  // namespace fbx::xserver
