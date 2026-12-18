#include "xserver/motion_engine.h"
#include <cmath>
#include <algorithm>

namespace fbx::xserver {

void MotionEngine::step(float dt, WindowStack& window_stack, bool reduce_motion) noexcept {
    // Premium Spring Constants (iOS-like damping)
    const float stiffness = 210.0f;
    const float damping = 28.0f;

    auto step_spring = [&](float& current, float target, float& velocity) {
        float force = -stiffness * (current - target) - damping * velocity;
        velocity += force * dt;
        current += velocity * dt;

        if (std::abs(current - target) < 0.01f && std::abs(velocity) < 0.01f) {
            current = target;
            velocity = 0.0f;
        }
    };

    // Reduce motion (accessibility): things are where they're going at once, and are
    // there or not (no fades either).
    auto move = [&](float& current, float target, float& velocity) {
        if (reduce_motion) { current = target; velocity = 0.0f; }
        else step_spring(current, target, velocity);
    };
    window_stack.setReduceMotion(reduce_motion);

    // Animate Global Scene Offset (Workspaces)
    move(window_stack.scene_offset_, window_stack.target_scene_offset_, window_stack.scene_velocity_);

    for (auto& w : window_stack.getWindowsMutable()) {
        move(w.position_.x_, w.target_position_.x_, w.velocity_.x_);
        move(w.position_.y_, w.target_position_.y_, w.velocity_.y_);

        move(w.size_.width_, w.target_size_.width_, w.size_velocity_.width_);
        move(w.size_.height_, w.target_size_.height_, w.size_velocity_.height_);

        move(w.scale_, w.target_scale_, w.scale_velocity_);
        move(w.opacity_, w.target_opacity_, w.opacity_velocity_);
        // Back to its size: shrunk about its middle again (it came out of its button).
        if (w.scale_ == 1.0f && w.target_scale_ == 1.0f) w.scale_about_ = Window::About::Middle;
    }

    // Closed ones fade, a little smaller, and are gone when they can't be seen.
    auto& fading = window_stack.fading();
    for (auto& w : fading) {
        move(w.scale_, w.target_scale_, w.scale_velocity_);
        move(w.opacity_, w.target_opacity_, w.opacity_velocity_);
    }
    std::erase_if(fading, [](const Window& w) { return w.opacity_ <= 0.02f; });
}

} // namespace fbx::xserver
