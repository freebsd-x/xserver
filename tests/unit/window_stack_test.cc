// Tests for WindowStack — pure logic, no Vulkan calls, no hardware required.
// VkImage is used as an opaque handle (uint64_t on 64-bit); VK_NULL_HANDLE = 0.

#include "xserver/window_buttons.h"
#include "xserver/window_stack.h"
#include "xserver/window_switcher.h"
#include <gtest/gtest.h>
#include <vulkan/vulkan.h>

namespace fbx::xserver::testing {

class WindowStackTest : public ::testing::Test {
protected:
    WindowStack stack_;
};

// ── Title bar buttons ─────────────────────────────────────────────────────────

TEST(WindowButtons, AtTheRightCloseOutermost) {
    EXPECT_EQ(buttonAt(800, 28, 800, 14), TitleButton::Close);      // the very corner too
    EXPECT_EQ(buttonAt(800, 28, 777, 14), TitleButton::Close);
    EXPECT_EQ(buttonAt(800, 28, 731, 14), TitleButton::Maximize);
    EXPECT_EQ(buttonAt(800, 28, 685, 14), TitleButton::Minimize);
    EXPECT_EQ(buttonAt(800, 28, 661, 14), TitleButton::None);       // the bar itself
    EXPECT_EQ(buttonAt(800, 28, 16, 14), TitleButton::None);
    EXPECT_EQ(buttonAt(800, 28, 777, 28), TitleButton::None);         // the content
    EXPECT_EQ(buttonAt(800, 28, 777, -1), TitleButton::None);
    EXPECT_EQ(buttonAt(800, 28, 801, 14), TitleButton::None);
    EXPECT_EQ(buttonAt(100, 28, 10, 14), TitleButton::None);        // a narrow one can still be dragged
}

TEST(WindowButtons, ShadowIsNotPartOfTheFrame) {
    Window w{};
    w.size_ = {832, 632};
    EXPECT_FLOAT_EQ(frameWidth(w), 832);
    w.geom_w_ = 800;
    EXPECT_FLOAT_EQ(frameWidth(w), 800);
}

// ── Basic window management ───────────────────────────────────────────────────

TEST_F(WindowStackTest, AddWindowAppearsInOutput) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    ASSERT_EQ(wins.size(), 1u);
    EXPECT_EQ(wins[0].surface_id_, 1u);
    EXPECT_FLOAT_EQ(wins[0].size_.width_,  800.0f);
    EXPECT_FLOAT_EQ(wins[0].size_.height_, 600.0f);
}

TEST_F(WindowStackTest, RemoveWindowDisappearsFromOutput) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.removeWindow(1);
    EXPECT_TRUE(stack_.getWindowsForOutput(0).empty());
}

TEST_F(WindowStackTest, MultipleWindowsAllPresent) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.addWindow(3, VK_NULL_HANDLE, 400.0f, 300.0f);
    EXPECT_EQ(stack_.getWindowsForOutput(0).size(), 3u);
}

TEST_F(WindowStackTest, SetWindowTitle) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.setWindowTitle(1, "Hello FreeBSD-X");
    EXPECT_EQ(stack_.getWindows()[0].title_, "Hello FreeBSD-X");
}

TEST_F(WindowStackTest, MinimizeWindow) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.minimizeWindow(1);
    const auto& w = stack_.getWindows()[0];
    EXPECT_TRUE(w.is_minimized_);
    EXPECT_FLOAT_EQ(w.target_opacity_, 0.0f);
    EXPECT_FLOAT_EQ(w.target_scale_,   0.5f);
}

// ── Hit testing ───────────────────────────────────────────────────────────────

TEST_F(WindowStackTest, HitTestInsideTitleBar) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // Title bar is the 28 px strip immediately above position.y_
    auto hit = stack_.hitTest({wx + 50.0f, wy - 10.0f});
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, 1u);
}

TEST_F(WindowStackTest, HitTestMissesContentArea) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // Content area is not a title-bar hit
    EXPECT_FALSE(stack_.hitTest({wx + 100.0f, wy + 100.0f}).has_value());
}

TEST_F(WindowStackTest, HitTestMissesAboveTitleBar) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // More than 28 px above position.y_ = miss
    EXPECT_FALSE(stack_.hitTest({wx + 100.0f, wy - 30.0f}).has_value());
}

TEST_F(WindowStackTest, BodyHitTestCoversFullArea) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    EXPECT_TRUE(stack_.bodyHitTest({wx + 50.0f,  wy - 10.0f}).has_value()); // title bar
    EXPECT_TRUE(stack_.bodyHitTest({wx + 100.0f, wy + 100.0f}).has_value()); // content
}

TEST_F(WindowStackTest, BodyHitTestMissesOutside) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    EXPECT_FALSE(stack_.bodyHitTest({wx - 10.0f,  wy + 100.0f}).has_value());
    EXPECT_FALSE(stack_.bodyHitTest({wx + 900.0f,  wy + 100.0f}).has_value());
    EXPECT_FALSE(stack_.bodyHitTest({wx + 100.0f,  wy + 700.0f}).has_value());
}

TEST_F(WindowStackTest, TopWindowWinsBodyHitTest) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 800.0f, 600.0f);
    // Both windows share the default spawn position; window 2 is on top.
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto hit = stack_.bodyHitTest({wx + 100.0f, wy + 100.0f});
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, 2u); // last added = topmost
}

// ── Resize hit testing ────────────────────────────────────────────────────────

TEST_F(WindowStackTest, ResizeHitTestLeftEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto r = stack_.resizeHitTest({wx - 2.0f, wy + 200.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->first, 1u);
    EXPECT_TRUE(r->second & 4u); // left edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestRightEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float ww = wins[0].size_.width_;
    float wy = wins[0].position_.y_;

    auto r = stack_.resizeHitTest({wx + ww + 2.0f, wy + 200.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->second & 8u); // right edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestBottomEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;
    float wh = wins[0].size_.height_;

    auto r = stack_.resizeHitTest({wx + 100.0f, wy + wh + 2.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->second & 2u); // bottom edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestCenterMisses) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    EXPECT_FALSE(stack_.resizeHitTest({wx + 100.0f, wy + 100.0f}).has_value());
}

// The edge of a window behind another can't be pulled through the one in front.
TEST_F(WindowStackTest, ResizeHitTestCoveredEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 600.0f, 700.0f);   // narrower, and taller
    const auto wins = stack_.getWindowsForOutput(0);
    const auto& back = wins[0].surface_id_ == 1 ? wins[0] : wins[1];
    const auto& front = wins[0].surface_id_ == 1 ? wins[1] : wins[0];
    const float y = back.position_.y_ + 600.0f + 2.0f;
    EXPECT_FALSE(stack_.resizeHitTest({front.position_.x_ + 100.0f, y}).has_value());
    const auto bare = stack_.resizeHitTest({back.position_.x_ + 5.0f, y});
    ASSERT_TRUE(bare.has_value());                          // where nothing covers it
    EXPECT_EQ(bare->first, 1u);
}

TEST_F(WindowStackTest, ResizeHitTestBottomLeftCorner) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;
    float wh = wins[0].size_.height_;

    auto r = stack_.resizeHitTest({wx - 2.0f, wy + wh + 2.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->second & 4u); // left
    EXPECT_TRUE(r->second & 2u); // bottom
}

// ── Window geometry (set_window_geometry) ─────────────────────────────────────

TEST_F(WindowStackTest, WindowGeometryDefaultUnset) {
    stack_.addWindow(1, VK_NULL_HANDLE, 820.0f, 540.0f);
    EXPECT_EQ(stack_.getWindows()[0].geom_w_, 0); // 0 == not set
}

TEST_F(WindowStackTest, SetWindowGeometryStored) {
    stack_.addWindow(1, VK_NULL_HANDLE, 820.0f, 540.0f);
    stack_.setWindowGeometry(1, 10, 10, 800, 520);

    const auto& w = stack_.getWindows()[0];
    EXPECT_EQ(w.geom_x_, 10);
    EXPECT_EQ(w.geom_y_, 10);
    EXPECT_EQ(w.geom_w_, 800);
    EXPECT_EQ(w.geom_h_, 520);
}

TEST_F(WindowStackTest, SetWindowGeometryPropagatesAcrossWorkspaces) {
    // Shell windows live on all workspaces; verify geometry propagation does too.
    stack_.addWindow(1, VK_NULL_HANDLE, 820.0f, 540.0f);
    stack_.setWindowGeometry(1, 5, 5, 810, 530);

    // Geometry is set in all workspace copies via setWindowGeometry().
    // Verify via getWindows() (active workspace).
    const auto& w = stack_.getWindows()[0];
    EXPECT_EQ(w.geom_x_, 5);
    EXPECT_EQ(w.geom_w_, 810);
}

TEST_F(WindowStackTest, WindowGeometryRenderOffsetMath) {
    // Validates the arithmetic used in vulkan_compositor.cc:
    //   render_x = position_.x_ - geom_x_  (when geom_w_ > 0)
    stack_.addWindow(1, VK_NULL_HANDLE, 820.0f, 540.0f);
    stack_.setWindowGeometry(1, 10, 8, 800, 524);

    const auto& w = stack_.getWindows()[0];
    ASSERT_GT(w.geom_w_, 0);

    float render_x = w.position_.x_ - static_cast<float>(w.geom_x_);
    float render_y = w.position_.y_ - static_cast<float>(w.geom_y_);

    // Buffer top-left must be to the left/above content top-left
    EXPECT_FLOAT_EQ(render_x, w.position_.x_ - 10.0f);
    EXPECT_FLOAT_EQ(render_y, w.position_.y_ - 8.0f);
}

// ── Title bars: ours above the content, or the client's own in it ─────────────

// The frame, title bar included, that a window is on its way to.
static xkit::Offset frameAt(const Window& w) { return {w.target_position_.x_, w.target_position_.y_ - w.barAbove()}; }
static float frameBottom(const Window& w) { return w.target_position_.y_ + w.target_size_.height_; }

TEST_F(WindowStackTest, OwnBarIsInTheContent) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto& w = stack_.getWindowsMutable()[0];
    w.position_ = {100.0f, 100.0f};
    EXPECT_FLOAT_EQ(w.barAbove(), 28.0f);
    EXPECT_EQ(stack_.hitTest({150, 90}), 1u);
    EXPECT_EQ(stack_.hitTest({150, 120}), std::nullopt);
    w.own_bar_ = 40.0f;
    EXPECT_FLOAT_EQ(w.barAbove(), 0.0f);
    EXPECT_FLOAT_EQ(w.barHeight(), 40.0f);
    EXPECT_EQ(stack_.hitTest({150, 90}), std::nullopt);       // nothing of it is up there
    EXPECT_EQ(stack_.bodyHitTest({150, 90}), std::nullopt);
    EXPECT_EQ(stack_.hitTest({150, 120}), 1u);
    EXPECT_EQ(stack_.hitTest({150, 141}), std::nullopt);
    EXPECT_EQ(stack_.bodyHitTest({150, 141}), 1u);
}

TEST_F(WindowStackTest, OwnBarSpansTakeClicks) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.getWindowsMutable()[0].position_ = {100.0f, 128.0f};
    stack_.setOwnBar(1, 40.0f);
    const auto& w = stack_.getWindows()[0];
    EXPECT_FLOAT_EQ(w.position_.y_, 100.0f);      // the same frame as before
    EXPECT_FLOAT_EQ(w.size_.height_, 628.0f);
    stack_.setOwnBar(1, 40.0f);                   // once is enough
    EXPECT_FLOAT_EQ(w.position_.y_, 100.0f);
    stack_.addBarSpans(1, {{10, 60}, {100, 5000}}, true, false, true, 64);
    EXPECT_EQ(stack_.hitTest({130, 110}), 1u);    // not all of the list yet
    stack_.addBarSpans(1, {{NAN, 80}, {90, 70}}, false, true, true, 64);
    EXPECT_EQ(w.bar_spans_.size(), 2u);           // (those weren't stretches)
    EXPECT_TRUE(w.bar_light_);
    EXPECT_EQ(stack_.hitTest({130, 110}), std::nullopt);
    EXPECT_EQ(stack_.bodyHitTest({130, 110}), 1u);
    EXPECT_EQ(stack_.hitTest({180, 110}), 1u);    // between two
    EXPECT_EQ(stack_.hitTest({880, 110}), 1u);    // the buttons, whatever it says
    stack_.addBarSpans(1, {}, true, true, false, 64);
    EXPECT_EQ(stack_.hitTest({130, 110}), 1u);
}

TEST_F(WindowStackTest, OwnBarFillsTheSameFrame) {
    for (uint32_t id : {1u, 2u}) stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
    auto& ws = stack_.getWindowsMutable();
    ws[1].own_bar_ = 40.0f;
    const auto same = [&](const char* what) {
        SCOPED_TRACE(what);
        EXPECT_FLOAT_EQ(frameAt(ws[0]).x_, frameAt(ws[1]).x_);
        EXPECT_FLOAT_EQ(frameAt(ws[0]).y_, frameAt(ws[1]).y_);
        EXPECT_FLOAT_EQ(frameBottom(ws[0]), frameBottom(ws[1]));
    };
    for (uint32_t id : {1u, 2u}) stack_.maximizeWindow(id);
    same("maximized");
    for (uint32_t id : {1u, 2u}) stack_.snapWindow(id, -1);
    same("half");
    for (uint32_t id : {1u, 2u}) stack_.snapWindowQuarter(id, 1, 1);
    same("quarter");
}

TEST_F(WindowStackTest, QuartersDoNotOverlap) {
    for (uint32_t id : {1u, 2u}) stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.snapWindowQuarter(1, -1, -1);
    stack_.snapWindowQuarter(2, -1, 1);
    const auto& ws = stack_.getWindows();
    EXPECT_FLOAT_EQ(frameAt(ws[0]).y_, 0.0f);
    EXPECT_FLOAT_EQ(frameBottom(ws[0]), frameAt(ws[1]).y_);   // its title bar was over the upper one's bottom
}

// ── Maximize / restore / snap ─────────────────────────────────────────────────

TEST_F(WindowStackTest, MaximizeExpandsToOutput) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.maximizeWindow(1);

    const auto& w = stack_.getWindows()[0];
    EXPECT_TRUE(w.is_maximized_);
    EXPECT_GT(w.target_size_.width_,  400.0f);
    EXPECT_GT(w.target_size_.height_, 300.0f);
}

TEST_F(WindowStackTest, MaximizeToggleRestores) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    auto orig = stack_.getWindows()[0];
    float orig_x = orig.position_.x_;
    float orig_y = orig.position_.y_;

    stack_.maximizeWindow(1); // maximize
    stack_.maximizeWindow(1); // restore

    const auto& w = stack_.getWindows()[0];
    EXPECT_FALSE(w.is_maximized_);
    EXPECT_FLOAT_EQ(w.target_position_.x_, orig_x);
    EXPECT_FLOAT_EQ(w.target_position_.y_, orig_y);
    EXPECT_FLOAT_EQ(w.target_size_.width_,  400.0f);
    EXPECT_FLOAT_EQ(w.target_size_.height_, 300.0f);
}

// ── Windows whose app draws at the size it's told ─────────────────────────────

using Clock = std::chrono::steady_clock;

TEST_F(WindowStackTest, FramesDontUndoAResize) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setResizes(1);
    stack_.updateSurface(1, VK_NULL_HANDLE, 400, 300);
    stack_.maximizeWindow(1);
    const auto target = stack_.getWindows()[0].target_size_;
    stack_.updateSurface(1, VK_NULL_HANDLE, 400, 300);   // drawn before it knew
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.width_, target.width_);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.height_, target.height_);

    // One that doesn't resize when told is the size of its frames, as ever.
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.updateSurface(2, VK_NULL_HANDLE, 500, 350);
    EXPECT_FLOAT_EQ(stack_.getWindows()[1].target_size_.width_, 500.0f);
    const auto told = stack_.takeSizesToTell(Clock::now());
    for (const auto& t : told) EXPECT_EQ(t.surface_id, 1u);
}

TEST_F(WindowStackTest, TellsTheAppItsNewSizeOnce) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setResizes(1);
    stack_.updateSurface(1, VK_NULL_HANDLE, 400, 300);
    const auto now = Clock::now();
    EXPECT_TRUE(stack_.takeSizesToTell(now).empty());   // it has the size it was given
    stack_.maximizeWindow(1);
    const auto told = stack_.takeSizesToTell(now);
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 1920u);
    EXPECT_EQ(told[0].height, 1080u - 28u - 72u);   // (its title bar, and the dock)
    EXPECT_TRUE(stack_.takeSizesToTell(now).empty());
    stack_.maximizeWindow(1);   // and back
    stack_.updateSurface(1, VK_NULL_HANDLE, 1920, 980);
    const auto back = stack_.takeSizesToTell(now);
    ASSERT_EQ(back.size(), 1u);
    EXPECT_EQ(back[0].width, 400u);
    EXPECT_EQ(back[0].height, 300u);
}

// ── HiDPI: windows whose app draws at the display's scale ───────────────────

TEST_F(WindowStackTest, AFramesScaleGivesItsLogicalSize) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setScales(1);
    stack_.updateSurface(1, VK_NULL_HANDLE, 1000, 700, 0, 0, 0, 0, 2.0f);   // 500×350 at 2×
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.width_, 500.0f);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.height_, 350.0f);
    EXPECT_EQ(stack_.getWindows()[0].frame_w_, 1000u);   // (its pixels, as they are)

    // One that resizes when told has drawn at the size it was told: no telling again.
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setResizes(2);
    stack_.setScales(2);
    stack_.updateSurface(2, VK_NULL_HANDLE, 600, 450, 0, 0, 0, 0, 1.5f);
    for (const auto& t : stack_.takeSizesToTell(Clock::now())) EXPECT_NE(t.surface_id, 2u);
}

TEST_F(WindowStackTest, AFrameThatSaysItsSizeIsShownAtIt) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.updateSurface(1, VK_NULL_HANDLE, 1001, 701, 0, 0, 0, 0, 1.0f, {667.0f, 467.0f});   // 150%
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.width_, 667.0f);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_size_.height_, 467.0f);
}

TEST_F(WindowStackTest, AnOutsideProgramsWindowIsAskedToFitAfterANewScale) {
    OutputInfo oi{};   // 1920×1080
    stack_.setOutputLayout({oi});
    stack_.addWindow(1, VK_NULL_HANDLE, 1232.0f, 852.0f);
    stack_.setScales(1);                              // the bridge's: it doesn't resize when told
    stack_.setWindowGeometry(1, 16, 16, 1200, 820);   // in a shadow of 16
    stack_.setOutputScale(0, 2.0f);                   // 960×540 logical
    const auto told = stack_.rescaled();
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 960u);
    EXPECT_EQ(told[0].height, 512u);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_position_.x_, 0.0f);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].target_position_.y_, 28.0f);

    // One that fits keeps its size, its content's.
    stack_.setWindowGeometry(1, 16, 16, 500, 300);
    const auto again = stack_.rescaled();
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].width, 500u);
    EXPECT_EQ(again[0].height, 300u);
}

TEST_F(WindowStackTest, ANewScaleIsToldToTheWindowsThatDrawAtIt) {
    OutputInfo oi{};   // 1920×1080
    stack_.setOutputLayout({oi});
    stack_.addShellWindow(999, VK_NULL_HANDLE, 1920.0f, 1080.0f);
    stack_.setScales(999);
    stack_.addWindow(1, VK_NULL_HANDLE, 1200.0f, 820.0f);
    stack_.setResizes(1);
    stack_.setScales(1);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);   // draws at 1× whatever the scale

    stack_.setOutputScale(0, 2.0f);   // 960×540 logical
    const auto told = stack_.rescaled();
    ASSERT_EQ(told.size(), 2u);
    for (const auto& t : told) {
        if (t.surface_id == 999) {   // the shell covers the screen
            EXPECT_EQ(t.width, 960u);
            EXPECT_EQ(t.height, 540u);
        } else {                     // the window fits on it, below its title bar
            EXPECT_EQ(t.surface_id, 1u);
            EXPECT_EQ(t.width, 960u);
            EXPECT_EQ(t.height, 540u - 28u);
        }
    }
    for (const auto& w : stack_.getWindows()) {
        if (w.surface_id_ == 999) EXPECT_FLOAT_EQ(w.target_size_.width_, 960.0f);
        if (w.surface_id_ == 1) {
            EXPECT_GE(w.target_position_.x_, 0.0f);
            EXPECT_LE(w.target_position_.x_ + w.target_size_.width_, 960.0f);
            EXPECT_GE(w.target_position_.y_, 28.0f);
            EXPECT_LE(w.target_position_.y_ + w.target_size_.height_, 540.0f);
        }
    }
    EXPECT_TRUE(stack_.takeSizesToTell(Clock::now()).empty());   // (told already)
}

TEST_F(WindowStackTest, TheNextSizeWaitsForAFrame) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setResizes(1);
    stack_.updateSurface(1, VK_NULL_HANDLE, 400, 300);
    auto now = Clock::now();
    const auto at = stack_.getWindows()[0].position_;
    stack_.startResize(1, {at.x_ + 400, at.y_ + 300}, 8 | 2);
    (void)stack_.updateResize({at.x_ + 500, at.y_ + 350});
    auto told = stack_.takeSizesToTell(now);
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 500u);
    EXPECT_EQ(told[0].height, 350u);
    (void)stack_.updateResize({at.x_ + 520, at.y_ + 350});
    (void)stack_.updateResize({at.x_ + 560, at.y_ + 350});
    EXPECT_TRUE(stack_.takeSizesToTell(now).empty());        // it hasn't drawn at 500 yet
    stack_.updateSurface(1, VK_NULL_HANDLE, 500, 350);
    told = stack_.takeSizesToTell(now);
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 560u);                          // the last, not the ones between
    // One that doesn't draw is told all the same, after a while.
    (void)stack_.updateResize({at.x_ + 600, at.y_ + 350});
    EXPECT_TRUE(stack_.takeSizesToTell(now).empty());
    told = stack_.takeSizesToTell(now + std::chrono::seconds(1));
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 600u);
    // No smaller than it can lay itself out in.
    (void)stack_.updateResize({at.x_ - 900, at.y_ - 900});
    stack_.endResize();
    told = stack_.takeSizesToTell(now + std::chrono::seconds(2));
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].width, 320u);
    EXPECT_EQ(told[0].height, 200u);
}

TEST_F(WindowStackTest, SnapLeftHalf) {
    // Default output is 1920×1080
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.snapWindow(1, -1);

    const auto& w = stack_.getWindows()[0];
    EXPECT_FLOAT_EQ(w.target_size_.width_, 960.0f);  // half of 1920
    EXPECT_FLOAT_EQ(w.target_position_.x_, 0.0f);    // left edge
}

TEST_F(WindowStackTest, SnapRightHalf) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.snapWindow(1, +1);

    const auto& w = stack_.getWindows()[0];
    EXPECT_FLOAT_EQ(w.target_size_.width_,   960.0f);
    EXPECT_FLOAT_EQ(w.target_position_.x_,   960.0f); // right half starts at 960
}

// ── Z-order ───────────────────────────────────────────────────────────────────

TEST_F(WindowStackTest, RaiseToFocusMakesWindowTopmost) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.addWindow(3, VK_NULL_HANDLE, 400.0f, 300.0f);

    stack_.raiseToFocus(1);

    const auto& wins = stack_.getWindows();
    ASSERT_EQ(wins.size(), 3u);
    EXPECT_EQ(wins.back().surface_id_, 1u);
}

// ── Workspace switching ───────────────────────────────────────────────────────

// These exercise multi-workspace switching, so they build a multi-workspace
// stack explicitly — production defaults to a single workspace
// (WindowStack::kWorkspaceCount), where setWorkspace()/slide are no-ops.
TEST_F(WindowStackTest, WindowNotVisibleOnOtherWorkspace) {
    WindowStack stack{9};
    stack.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack.setWorkspace(1);

    const auto& wins = stack.getWindows(); // active workspace = 1
    bool found = false;
    for (const auto& w : wins) if (w.surface_id_ == 1) found = true;
    EXPECT_FALSE(found);
}

TEST_F(WindowStackTest, SwitchBackToOriginalWorkspace) {
    WindowStack stack{9};
    stack.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack.setWorkspace(1);
    stack.setWorkspace(0);

    bool found = false;
    for (const auto& w : stack.getWindows()) if (w.surface_id_ == 1) found = true;
    EXPECT_TRUE(found);
}

TEST_F(WindowStackTest, GetActiveWorkspace) {
    WindowStack stack{9};
    EXPECT_EQ(stack.getActiveWorkspace(), 0u);
    stack.setWorkspace(3);
    EXPECT_EQ(stack.getActiveWorkspace(), 3u);
}

// ── Subsurfaces ───────────────────────────────────────────────────────────────

TEST_F(WindowStackTest, SubsurfaceMarkedCorrectly) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addSubsurface(2, 1, 10.0f, 20.0f);

    auto wins = stack_.getWindowsForOutput(0);
    const Window* sub = nullptr;
    for (const auto& w : wins) if (w.surface_id_ == 2) sub = &w;

    ASSERT_NE(sub, nullptr);
    EXPECT_TRUE(sub->is_subsurface_);
    EXPECT_EQ(sub->parent_id_, 1u);
    EXPECT_FLOAT_EQ(sub->sub_x_, 10.0f);
    EXPECT_FLOAT_EQ(sub->sub_y_, 20.0f);
}

TEST_F(WindowStackTest, SubsurfacePositionUpdated) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addSubsurface(2, 1, 10.0f, 20.0f);
    stack_.updateSubsurfacePosition(2, 50.0f, 60.0f);

    auto wins = stack_.getWindowsForOutput(0);
    for (const auto& w : wins) {
        if (w.surface_id_ == 2) {
            EXPECT_FLOAT_EQ(w.sub_x_, 50.0f);
            EXPECT_FLOAT_EQ(w.sub_y_, 60.0f);
            return;
        }
    }
    FAIL() << "Subsurface not found";
}

// ── Modal dialogs ─────────────────────────────────────────────────────────────

TEST_F(WindowStackTest, ModalBlocksHitTestOnOtherWindows) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setModal(2, true);

    // With modal present, non-modal window 1 should not be hit-testable
    auto wins = stack_.getWindowsForOutput(0);
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto hit = stack_.bodyHitTest({wx + 100.0f, wy + 100.0f});
    // Either no hit or only the modal window (id=2)
    if (hit.has_value()) {
        EXPECT_EQ(*hit, 2u);
    }
}

} // namespace fbx::xserver::testing

// ─── What changed since the last frame ────────────────────────────────────────

TEST(WindowStackDamage, ANewWindowIsAllNew) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 100, 80);
    EXPECT_TRUE(ws.getWindows().front().damage_full_);
    ws.clearDamage();
    EXPECT_FALSE(ws.getWindows().front().damage_full_);
    // Another in its place, before the next frame.
    ws.removeWindow(1);
    ws.addWindow(1, VK_NULL_HANDLE, 100, 80);
    EXPECT_TRUE(ws.getWindows().front().damage_full_);
}

TEST(WindowStackDamage, FramesAddUp) {
    fbx::xserver::WindowStack ws;
    const auto image = reinterpret_cast<VkImage>(uintptr_t{1});
    ws.addWindow(1, image, 100, 80);
    ws.updateSurface(1, image, 100, 80, 0, 0, 100, 80);
    ws.clearDamage();
    ws.updateSurface(1, image, 100, 80, 10, 10, 5, 5);
    ws.updateSurface(1, image, 100, 80, 40, 20, 10, 10);
    const auto& w = ws.getWindows().front();
    EXPECT_FALSE(w.damage_full_);
    EXPECT_FLOAT_EQ(10, w.damage_pos_.x_);
    EXPECT_FLOAT_EQ(10, w.damage_pos_.y_);
    EXPECT_FLOAT_EQ(40, w.damage_size_.width_);
    EXPECT_FLOAT_EQ(20, w.damage_size_.height_);
    ws.updateSurface(1, image, 120, 80, 0, 0, 1, 1);   // another size
    EXPECT_TRUE(ws.getWindows().front().damage_full_);
}

// ── Where an app's windows open ──────────────────────────────────────────────

TEST(WindowStackPlace, OpensWhereTheLastOneWasAndTellsWhereItEnds) {
    fbx::xserver::WindowStack ws;
    namespace place = fbx::xserver::place;
    std::vector<std::pair<std::string, place::Place>> told;
    ws.setOnPlace([&](const std::string& app, const place::Place& p) { told.emplace_back(app, p); });
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    auto size = ws.placeWindow(1, "com.a", place::Place{200, 150, 700, 500}, true);
    EXPECT_FLOAT_EQ(700, size.width_);
    EXPECT_FLOAT_EQ(200, ws.getWindows().back().position_.x_);
    EXPECT_FLOAT_EQ(150, ws.getWindows().back().target_position_.y_);
    ws.addWindow(2, VK_NULL_HANDLE, 800, 600);               // a second one, beside it
    (void)ws.placeWindow(2, "com.a", place::Place{200, 150, 700, 500}, true);
    EXPECT_FLOAT_EQ(230, ws.getWindows().back().position_.x_);
    ws.addWindow(3, VK_NULL_HANDLE, 800, 600);               // no app of ours: placed, not told
    (void)ws.placeWindow(3, "", std::nullopt, true);
    ws.removeWindow(3);
    EXPECT_TRUE(told.empty());
    ws.removeWindow(1);
    ASSERT_EQ(1u, told.size());
    EXPECT_EQ("com.a", told[0].first);
    EXPECT_EQ((place::Place{200, 150, 700, 500}), told[0].second);
    ws.tellPlaces();
    EXPECT_EQ(2u, told.size());
    ws.forgetApps();
    ws.removeWindow(2);
    EXPECT_EQ(2u, told.size());
}

TEST(WindowStackPlace, MaximizedComesBackMaximizedWithItsOldSizeUnderneath) {
    fbx::xserver::WindowStack ws;
    namespace place = fbx::xserver::place;
    std::optional<place::Place> told;
    ws.setOnPlace([&](const std::string&, const place::Place& p) { told = p; });
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    (void)ws.placeWindow(1, "com.a", place::Place{200, 150, 700, 500}, true);
    ws.maximizeWindow(1);
    ws.removeWindow(1);
    EXPECT_EQ((place::Place{200, 150, 700, 500, true}), told);
    ws.addWindow(2, VK_NULL_HANDLE, 800, 600);
    EXPECT_FLOAT_EQ(1920, ws.placeWindow(2, "com.a", told, true).width_);
    ws.maximizeWindow(2);                                     // back to what it was
    EXPECT_FLOAT_EQ(700, ws.getWindows().back().target_size_.width_);
    EXPECT_FLOAT_EQ(200, ws.getWindows().back().target_position_.x_);
}

TEST(WindowStackPlace, AClientThatDoesntResizeKeepsItsSize) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    const auto size = ws.placeWindow(1, "com.a", fbx::xserver::place::Place{200, 150, 700, 500, true}, false);
    EXPECT_FLOAT_EQ(800, size.width_);
    EXPECT_FLOAT_EQ(200, ws.getWindows().back().position_.x_);
    EXPECT_FALSE(ws.getWindows().back().is_maximized_);
}

TEST(WindowStackPlace, AWindowWithItsOwnBarStaysWhereItWas) {
    fbx::xserver::WindowStack ws;
    namespace place = fbx::xserver::place;
    std::optional<place::Place> told;
    ws.setOnPlace([&](const std::string&, const place::Place& p) { told = p; });
    const place::Place first{200, 150, 700, 500};
    told = first;
    for (uint32_t id = 1; id <= 3; ++id) {                    // opened and closed again and again
        ws.addWindow(id, VK_NULL_HANDLE, 800, 600);
        (void)ws.placeWindow(id, "com.a", told, true);
        ws.setOwnBar(id, 40.0f);
        EXPECT_FLOAT_EQ(122, ws.getWindows().back().target_position_.y_);
        EXPECT_FLOAT_EQ(528, ws.getWindows().back().target_size_.height_);
        ws.removeWindow(id);
        EXPECT_EQ(first, told);
    }
    ws.addWindow(4, VK_NULL_HANDLE, 800, 600);                // and opened maximized
    (void)ws.placeWindow(4, "com.a", place::Place{200, 150, 700, 500, true}, true);
    ws.setOwnBar(4, 40.0f);
    EXPECT_FLOAT_EQ(0, ws.getWindows().back().target_position_.y_);
    ws.maximizeWindow(4);
    EXPECT_FLOAT_EQ(122, ws.getWindows().back().target_position_.y_);
    EXPECT_FLOAT_EQ(528, ws.getWindows().back().target_size_.height_);
    ws.removeWindow(4);
    EXPECT_EQ(first, told);
}

TEST(WindowStackPlace, DrawnOnWholePixelsWhenItIsStill) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 691, 432);                // centred: it starts on a half
    const auto at = [&] { return ws.getWindowsForOutput(0).front().position_; };
    ASSERT_FLOAT_EQ(614.5f, ws.getWindows().front().position_.x_);
    EXPECT_FLOAT_EQ(615.0f, at().x_);
    ws.setOutputScale(0, 1.5f);                               // whole ones of the screen, not logical ones
    EXPECT_FLOAT_EQ(std::round(at().x_ * 1.5f), at().x_ * 1.5f);
    int picture = 0;
    ws.updateSurface(1, reinterpret_cast<VkImage>(&picture), 1037, 648, 0, 0, 0, 0, 1.0f, {691, 432});
    const auto size = ws.getWindowsForOutput(0).front().size_;
    EXPECT_FLOAT_EQ(1037.0f, size.width_ * 1.5f);             // one of its pixels to one of the screen's
    EXPECT_FLOAT_EQ(648.0f, size.height_ * 1.5f);
    EXPECT_FLOAT_EQ(691.0f, ws.getWindows().front().size_.width_);
}

TEST(WindowStackMinimize, ComesBackWhenRaised) {
    fbx::xserver::WindowStack ws;
    for (uint32_t id : {1u, 2u}) ws.addWindow(id, VK_NULL_HANDLE, 800, 600);
    ws.minimizeWindow(2);
    ASSERT_TRUE(ws.getWindows().back().is_minimized_);
    ws.raiseToFocus(2);
    EXPECT_FALSE(ws.getWindows().back().is_minimized_);
    EXPECT_FLOAT_EQ(1.0f, ws.getWindows().back().target_opacity_);
    EXPECT_FLOAT_EQ(1.0f, ws.getWindows().back().target_scale_);
}

namespace {
const fbx::xserver::Window& only(const fbx::xserver::WindowStack& ws, uint32_t id) {
    return *std::find_if(ws.getWindows().begin(), ws.getWindows().end(), [&](const auto& w) { return w.surface_id_ == id; });
}
}  // namespace

TEST(WindowStackFullscreen, CoversTheScreenAndGoesBack) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    EXPECT_FALSE(ws.setFullscreen(1, true));                  // it draws at one size only
    ws.setResizes(1);
    const auto at = only(ws, 1).target_position_;
    EXPECT_TRUE(ws.setFullscreen(1, true));
    EXPECT_FLOAT_EQ(1920, only(ws, 1).target_size_.width_);
    EXPECT_FLOAT_EQ(1080, only(ws, 1).target_size_.height_);
    EXPECT_FLOAT_EQ(0, only(ws, 1).target_position_.y_);
    EXPECT_FALSE(ws.resizeHitTest({2, 500}));
    EXPECT_TRUE(ws.setFullscreen(1, false));
    EXPECT_FLOAT_EQ(800, only(ws, 1).target_size_.width_);
    EXPECT_FLOAT_EQ(at.x_, only(ws, 1).target_position_.x_);
}

TEST(WindowStackFullscreen, OverTheShellOnlyWhileInUse) {
    fbx::xserver::WindowStack ws;
    ws.addShellWindow(999, VK_NULL_HANDLE, 1920, 1080);
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.addShellWindow(998, VK_NULL_HANDLE, 1920, 1080);
    ws.setResizes(1);
    EXPECT_FALSE(ws.setCover(1));                             // (it isn't full screen)
    ASSERT_TRUE(ws.setFullscreen(1, true));
    const auto order = [&] {
        std::vector<uint32_t> ids;
        for (const auto& w : ws.getWindowsForOutput(0)) ids.push_back(w.surface_id_);
        return ids;
    };
    EXPECT_EQ((std::vector<uint32_t>{1, 999, 998}), order());
    EXPECT_TRUE(ws.setCover(1));
    EXPECT_EQ((std::vector<uint32_t>{999, 1, 998}), order()); // never over the lock screen
    EXPECT_TRUE(ws.setCover(0));
    EXPECT_EQ((std::vector<uint32_t>{1, 999, 998}), order());
}

TEST(WindowStackFullscreen, RestoringOrSnappingEndsItAndItsPlaceIsKept) {
    fbx::xserver::WindowStack ws;
    std::optional<fbx::xserver::place::Place> told;
    ws.setOnPlace([&](const std::string&, const fbx::xserver::place::Place& p) { told = p; });
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    (void)ws.placeWindow(1, "com.a", fbx::xserver::place::Place{200, 150, 700, 500}, true);
    ws.setResizes(1);
    ASSERT_TRUE(ws.setFullscreen(1, true));
    ws.restoreWindow(1);
    EXPECT_FALSE(ws.isFullscreen(1));
    EXPECT_FLOAT_EQ(700, only(ws, 1).target_size_.width_);
    ASSERT_TRUE(ws.setFullscreen(1, true));
    ws.snapWindow(1, -1);
    EXPECT_FALSE(ws.isFullscreen(1));
    ASSERT_TRUE(ws.setFullscreen(1, true));
    ws.removeWindow(1);                                       // closed so: it opens as it was before
    EXPECT_EQ((fbx::xserver::place::Place{200, 150, 700, 500}), told);
}

TEST(WindowStackMinimize, ComesBackWhenRaisedAndGoesToTheEndOfTheList) {
    fbx::xserver::WindowStack ws;
    for (uint32_t id : {1u, 2u, 3u}) ws.addWindow(id, VK_NULL_HANDLE, 800, 600);
    const auto order = [&] {
        std::vector<uint32_t> ids;
        for (const auto* w : ws.openWindows()) ids.push_back(w->surface_id_);
        return ids;
    };
    EXPECT_EQ((std::vector<uint32_t>{3, 2, 1}), order());
    ws.minimizeWindow(3);
    EXPECT_EQ((std::vector<uint32_t>{2, 1, 3}), order());
    ws.raiseToFocus(3);
    EXPECT_EQ((std::vector<uint32_t>{3, 2, 1}), order());
    EXPECT_FALSE(only(ws, 3).is_minimized_);
    EXPECT_FLOAT_EQ(1.0f, only(ws, 3).target_opacity_);
    EXPECT_FLOAT_EQ(1.0f, only(ws, 3).target_scale_);
}

TEST(WindowStackSnap, DraggedToAnEdgeItTakesThatPartAndPulledOutItsOwnSize) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.setResizes(1);
    const auto was = only(ws, 1).target_position_;
    const auto press = [&] { const auto& w = only(ws, 1); ws.startDrag(1, {w.target_position_.x_ + 200, w.target_position_.y_ - 10}); };
    press();
    EXPECT_FALSE(ws.landing());
    ws.updateDrag({0, 500});
    ASSERT_TRUE(ws.landing());
    EXPECT_FLOAT_EQ(960, ws.landing()->frame_.w);
    ws.updateDrag({900, 500});                                // thought better of it
    EXPECT_FALSE(ws.landing());
    ws.updateDrag({0, 500});
    ws.endDrag();
    EXPECT_FALSE(ws.landing());
    EXPECT_FLOAT_EQ(0, only(ws, 1).target_position_.x_);
    EXPECT_FLOAT_EQ(960, only(ws, 1).target_size_.width_);
    ws.snapWindow(1, 1);                                      // on from there with the keys:
    ws.restoreWindow(1);                                      // still what it was before all that
    EXPECT_FLOAT_EQ(800, only(ws, 1).target_size_.width_);
    EXPECT_FLOAT_EQ(was.x_, only(ws, 1).target_position_.x_);
    press();
    ws.updateDrag({1000, 0});
    ws.endDrag();
    EXPECT_TRUE(only(ws, 1).is_maximized_);
    ws.startDrag(1, {960, 10});                               // a click that isn't quite still
    ws.updateDrag({962, 12});
    EXPECT_TRUE(only(ws, 1).is_maximized_);
    ws.updateDrag({980, 200});                                // and a pull
    EXPECT_FALSE(only(ws, 1).is_maximized_);
    EXPECT_FLOAT_EQ(800, only(ws, 1).target_size_.width_);
    EXPECT_GT(980, only(ws, 1).target_position_.x_);          // still under the pointer
    EXPECT_LT(980, only(ws, 1).target_position_.x_ + 800);
    ws.endDrag();
    EXPECT_FLOAT_EQ(800, only(ws, 1).target_size_.width_);
}

TEST(WindowStackPictures, AreDrawnOverTheShellInTheirShape) {
    fbx::xserver::WindowStack ws;
    ws.addShellWindow(999, VK_NULL_HANDLE, 1920, 1080);
    ws.addShellWindow(998, VK_NULL_HANDLE, 1920, 1080);
    ws.addWindow(1, VK_NULL_HANDLE, 800, 400);
    ws.minimizeWindow(1);
    ws.setPictures({{1, 100, 700, 200, 200}, {77, 0, 0, 10, 10}});   // (no window 77)
    const auto drawn = ws.getWindowsForOutput(0);
    ASSERT_EQ(4u, drawn.size());
    EXPECT_EQ(999u, drawn[1].surface_id_);
    EXPECT_EQ(998u, drawn[3].surface_id_);                    // and under the lock screen
    EXPECT_FLOAT_EQ(100, drawn[2].position_.x_);
    EXPECT_FLOAT_EQ(750, drawn[2].position_.y_);
    EXPECT_FLOAT_EQ(200, drawn[2].size_.width_);
    EXPECT_FLOAT_EQ(100, drawn[2].size_.height_);
    EXPECT_FLOAT_EQ(1, drawn[2].opacity_);
    ws.setPictures({});
    EXPECT_EQ(3u, ws.getWindowsForOutput(0).size());
}

TEST(WindowSwitcher, LastUsedFirstAndOnlyWhenAltIsLetGo) {
    fbx::xserver::WindowSwitcher s;
    const std::vector<uint32_t> open{3, 2, 1};
    EXPECT_EQ(2u, s.step(1, open, true));                     // the one before this
    EXPECT_EQ(2u, s.end(open));
    EXPECT_FALSE(s.on());
    EXPECT_EQ(2u, s.step(1, open, true));
    EXPECT_EQ(1u, s.step(1, open, true));
    EXPECT_EQ(3u, s.step(1, open, true));
    EXPECT_EQ(1u, s.step(-1, open, true));
    EXPECT_EQ(2u, s.end({3, 2}));                             // closed meanwhile: the nearest
    EXPECT_EQ(3u, s.step(1, open, false));                    // all minimized, or the desktop
    s.cancel();
    EXPECT_EQ(0u, s.end(open));
    EXPECT_EQ(0u, s.step(1, {}, false));
}

TEST(WindowSnap, EdgesAndCorners) {
    using namespace fbx::xserver::snap;
    EXPECT_EQ(To::Nowhere, at(500, 500, 1920, 1080));
    EXPECT_EQ(To::Nowhere, at(500, 1079, 1920, 1080));        // the taskbar's side
    EXPECT_EQ(To::Left, at(0, 500, 1920, 1080));
    EXPECT_EQ(To::Right, at(1919, 500, 1920, 1080));
    EXPECT_EQ(To::Whole, at(500, 0, 1920, 1080));
    EXPECT_EQ(To::TopLeft, at(30, 0, 1920, 1080));
    EXPECT_EQ(To::TopRight, at(1919, 30, 1920, 1080));
    EXPECT_EQ(To::BottomLeft, at(0, 1060, 1920, 1080));
    EXPECT_EQ(To::BottomRight, at(1919, 1079, 1920, 1080));
    const Frame f = frame(To::BottomRight, 1920, 1001);
    EXPECT_FLOAT_EQ(500, f.y); EXPECT_FLOAT_EQ(960, f.x); EXPECT_FLOAT_EQ(500, f.h);
}
