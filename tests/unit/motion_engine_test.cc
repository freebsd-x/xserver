// Tests for MotionEngine — spring physics stepping on WindowStack.
// Validates convergence, overshoot clamping, and scene-offset animation.
// No hardware, no Vulkan calls — WindowStack is header-only pure logic.

#include "xserver/motion_engine.h"
#include "xserver/window_stack.h"
#include <gtest/gtest.h>
#include <cmath>

namespace fbx::xserver::testing {

// Helper: run the engine for N frames at fixed dt and return the window state.
static void stepN(WindowStack& ws, int frames, float dt = 1.0f / 60.0f) {
    for (int i = 0; i < frames; ++i)
        MotionEngine::step(dt, ws);
}

// ── Single-window position spring ─────────────────────────────────────────────

class MotionEngineTest : public ::testing::Test {
protected:
    WindowStack ws_;
};

TEST_F(MotionEngineTest, WindowConvergesToTargetPosition) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].position_       = {0.0f, 0.0f};
    wins[0].target_position_ = {200.0f, 100.0f};
    wins[0].velocity_       = {0.0f, 0.0f};

    stepN(ws_, 300); // ~5 s at 60 fps — plenty for stiffness=210, damping=28

    EXPECT_NEAR(wins[0].position_.x_, 200.0f, 0.5f);
    EXPECT_NEAR(wins[0].position_.y_, 100.0f, 0.5f);
}

TEST_F(MotionEngineTest, ReducedMotionJumpsAndDoesNotFade) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].position_        = {0.0f, 0.0f};
    wins[0].target_position_ = {200.0f, 100.0f};
    wins[0].scale_ = 0.8f;  wins[0].target_scale_ = 1.0f;
    wins[0].opacity_ = 0.0f; wins[0].target_opacity_ = 1.0f;
    ws_.target_scene_offset_ = -1920.0f;

    MotionEngine::step(1.0f / 60.0f, ws_, /*reduce_motion=*/true);

    EXPECT_FLOAT_EQ(wins[0].position_.x_, 200.0f);   // there in one frame
    EXPECT_FLOAT_EQ(wins[0].position_.y_, 100.0f);
    EXPECT_FLOAT_EQ(wins[0].scale_, 1.0f);
    EXPECT_FLOAT_EQ(ws_.scene_offset_, -1920.0f);
    EXPECT_FLOAT_EQ(wins[0].opacity_, 1.0f);          // no fade either (#36)
}

TEST_F(MotionEngineTest, WindowAlreadyAtTargetRemainsStable) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].position_        = {100.0f, 200.0f};
    wins[0].target_position_ = {100.0f, 200.0f};
    wins[0].velocity_        = {0.0f, 0.0f};

    stepN(ws_, 60);

    EXPECT_FLOAT_EQ(wins[0].position_.x_, 100.0f);
    EXPECT_FLOAT_EQ(wins[0].position_.y_, 200.0f);
}

TEST_F(MotionEngineTest, VelocityDampsToZeroAtRest) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].position_        = {0.0f, 0.0f};
    wins[0].target_position_ = {100.0f, 0.0f};
    wins[0].velocity_        = {500.0f, 0.0f}; // large initial kick

    stepN(ws_, 300);

    EXPECT_NEAR(wins[0].velocity_.x_, 0.0f, 0.01f);
    EXPECT_NEAR(wins[0].velocity_.y_, 0.0f, 0.01f);
}

// ── Size animation ────────────────────────────────────────────────────────────

TEST_F(MotionEngineTest, WindowConvergesToTargetSize) {
    ws_.addWindow(1, VK_NULL_HANDLE, 400, 300);
    auto& wins = ws_.getWindowsMutable();
    wins[0].size_            = {400.0f, 300.0f};
    wins[0].target_size_     = {1200.0f, 900.0f};
    wins[0].size_velocity_   = {0.0f, 0.0f};

    stepN(ws_, 300);

    EXPECT_NEAR(wins[0].size_.width_,  1200.0f, 1.0f);
    EXPECT_NEAR(wins[0].size_.height_,  900.0f, 1.0f);
}

// ── Opacity / scale spring ────────────────────────────────────────────────────

TEST_F(MotionEngineTest, OpacityConvergesToTarget) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].opacity_         = 0.0f;
    wins[0].target_opacity_  = 1.0f;
    wins[0].opacity_velocity_ = 0.0f;

    stepN(ws_, 300);

    EXPECT_NEAR(wins[0].opacity_, 1.0f, 0.01f);
}

TEST_F(MotionEngineTest, ScaleConvergesToTarget) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& wins = ws_.getWindowsMutable();
    wins[0].scale_         = 0.5f;
    wins[0].target_scale_  = 1.0f;
    wins[0].scale_velocity_ = 0.0f;

    stepN(ws_, 300);

    EXPECT_NEAR(wins[0].scale_, 1.0f, 0.01f);
}

// ── Scene offset (workspace pan) ──────────────────────────────────────────────

TEST_F(MotionEngineTest, SceneOffsetConvergesToTarget) {
    ws_.scene_offset_        = 0.0f;
    ws_.target_scene_offset_ = 1920.0f;
    ws_.scene_velocity_      = 0.0f;

    stepN(ws_, 300);

    EXPECT_NEAR(ws_.scene_offset_, 1920.0f, 1.0f);
}

TEST_F(MotionEngineTest, SceneOffsetAlreadyAtTargetIsStable) {
    ws_.scene_offset_        = 1920.0f;
    ws_.target_scene_offset_ = 1920.0f;
    ws_.scene_velocity_      = 0.0f;

    stepN(ws_, 60);

    EXPECT_FLOAT_EQ(ws_.scene_offset_, 1920.0f);
}

// ── Multiple windows animated independently ───────────────────────────────────

TEST_F(MotionEngineTest, MultipleWindowsConvergeIndependently) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws_.addWindow(2, VK_NULL_HANDLE, 400, 300);
    auto& wins = ws_.getWindowsMutable();

    wins[0].position_        = {0.0f, 0.0f};
    wins[0].target_position_ = {300.0f, 200.0f};
    wins[0].velocity_        = {0.0f, 0.0f};

    wins[1].position_        = {1000.0f, 800.0f};
    wins[1].target_position_ = {500.0f, 400.0f};
    wins[1].velocity_        = {0.0f, 0.0f};

    stepN(ws_, 300);

    EXPECT_NEAR(wins[0].position_.x_, 300.0f, 0.5f);
    EXPECT_NEAR(wins[0].position_.y_, 200.0f, 0.5f);
    EXPECT_NEAR(wins[1].position_.x_, 500.0f, 0.5f);
    EXPECT_NEAR(wins[1].position_.y_, 400.0f, 0.5f);
}

// ── Step with dt=0 is safe ────────────────────────────────────────────────────

TEST_F(MotionEngineTest, ZeroDtDoesNotCrash) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    EXPECT_NO_FATAL_FAILURE(MotionEngine::step(0.0f, ws_));
}

// ── #36: opening, closing, minimizing ─────────────────────────────────────────

static VkImage fakeImage() { return reinterpret_cast<VkImage>(uintptr_t{0x1000}); }

TEST_F(MotionEngineTest, OpensSmallerAndGrows) {
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& w = ws_.getWindowsMutable()[0];
    EXPECT_FLOAT_EQ(w.scale_, WindowStack::kOpeningScale);
    EXPECT_FLOAT_EQ(w.opacity_, 0.0f);
    stepN(ws_, 60);
    EXPECT_FLOAT_EQ(w.scale_, 1.0f);
    EXPECT_FLOAT_EQ(w.opacity_, 1.0f);
}

TEST_F(MotionEngineTest, DrawnShrunkAboutItsMiddle) {
    ws_.setScreenSize(1920, 1080);
    ws_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto& w = ws_.getWindowsMutable()[0];
    w.position_ = w.target_position_ = {100, 100};
    w.scale_ = w.target_scale_ = 0.5f;
    const auto drawn = ws_.getWindowsForOutput(0);
    ASSERT_EQ(drawn.size(), 1u);
    EXPECT_FLOAT_EQ(drawn[0].size_.width_, 400.0f);
    EXPECT_FLOAT_EQ(drawn[0].position_.x_ + drawn[0].size_.width_ * 0.5f, 500.0f);   // the same middle
    EXPECT_FLOAT_EQ(drawn[0].position_.y_ + drawn[0].size_.height_ * 0.5f, 400.0f);
    EXPECT_FLOAT_EQ(w.size_.width_, 800.0f);                                          // (where it is, for input)
}

TEST_F(MotionEngineTest, ClosedFadesOutThenGoes) {
    ws_.setScreenSize(1920, 1080);
    ws_.addWindow(1, fakeImage(), 800, 600);
    stepN(ws_, 60);
    ws_.removeWindow(1);
    EXPECT_TRUE(ws_.getWindows().empty());                 // gone for everything else
    ASSERT_EQ(ws_.fading().size(), 1u);
    ASSERT_EQ(ws_.getWindowsForOutput(0).size(), 1u);       // still drawn
    stepN(ws_, 4);
    ASSERT_EQ(ws_.fading().size(), 1u);
    EXPECT_LT(ws_.fading()[0].opacity_, 1.0f);
    EXPECT_LT(ws_.fading()[0].scale_, 1.0f);
    stepN(ws_, 60);
    EXPECT_TRUE(ws_.fading().empty());
    EXPECT_TRUE(ws_.getWindowsForOutput(0).empty());
}

TEST_F(MotionEngineTest, ClosedWithReduceMotionGoesAtOnce) {
    ws_.addWindow(1, fakeImage(), 800, 600);
    MotionEngine::step(1.0f / 60.0f, ws_, /*reduce_motion=*/true);
    ws_.removeWindow(1);
    EXPECT_TRUE(ws_.fading().empty());
}

TEST_F(MotionEngineTest, MinimizesIntoItsTaskbarButton) {
    ws_.setScreenSize(1920, 1080);
    ws_.addWindow(1, fakeImage(), 800, 600);
    stepN(ws_, 60);
    ws_.setTaskbarSpot(1, {500, 1050});
    ws_.minimizeWindow(1);
    stepN(ws_, 90);
    const auto& w = ws_.getWindows()[0];
    EXPECT_EQ(w.scale_about_, Window::About::Point);
    EXPECT_FLOAT_EQ(w.scale_, WindowStack::kMinimizedScale);
    const auto drawn = ws_.getWindowsForOutput(0);
    ASSERT_EQ(drawn.size(), 1u);
    const float cx = drawn[0].position_.x_ + drawn[0].size_.width_ * 0.5f, cy = drawn[0].position_.y_ + drawn[0].size_.height_ * 0.5f;
    EXPECT_NEAR(cx, 500.0f, 80.0f);                        // shrunk toward the button
    EXPECT_GT(cy, 900.0f);
    EXPECT_LT(drawn[0].size_.width_, 800.0f * 0.2f);

    ws_.raiseToFocus(1);                                   // back out of it
    stepN(ws_, 90);
    EXPECT_FLOAT_EQ(ws_.getWindows()[0].scale_, 1.0f);
    EXPECT_EQ(ws_.getWindows()[0].scale_about_, Window::About::Middle);
}

}  // namespace fbx::xserver::testing
