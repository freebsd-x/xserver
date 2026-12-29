#pragma once
#include <cstdint>

namespace fbx::xserver {

// How far the pointer or a wheel went comes in fractions, and is passed on in whole numbers:
// what's left over is kept for the next time. (Cut off, a slow pointer hardly moved, and a slow
// touchpad's scrolling, rounded up, ran ahead of the finger.)
class WholeSteps {
public:
    [[nodiscard]] int32_t of(double went) noexcept {
        rest_ += went;
        const auto whole = static_cast<int32_t>(rest_);
        rest_ -= whole;
        return whole;
    }

private:
    double rest_{0.0};
};

}  // namespace fbx::xserver
