#pragma once

#include "xserver/window_stack.h"

namespace fbx::xserver {

class MotionEngine {
public:
    // reduce_motion: positions, sizes and scale jump to their targets; fades still ease.
    static void step(float dt, WindowStack& window_stack, bool reduce_motion = false) noexcept;
};

} // namespace fbx::xserver
