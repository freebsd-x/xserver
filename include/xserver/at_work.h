#pragma once
#include <atomic>

// The computer is at something that's asked for and takes its time, with nobody at the keys:
// an app or an update being installed, a backup, a download. It doesn't go to sleep by itself
// in the middle of that (IdleService's `working`); from its end, the time counts anew.
namespace fbx::xserver {

class AtWork {
public:
    AtWork() noexcept { ++count(); }
    ~AtWork() { --count(); }
    AtWork(const AtWork&) = delete;
    AtWork& operator=(const AtWork&) = delete;

    [[nodiscard]] static bool any() noexcept { return count() > 0; }

private:
    static std::atomic<int>& count() noexcept { static std::atomic<int> n{0}; return n; }
};

}  // namespace fbx::xserver
