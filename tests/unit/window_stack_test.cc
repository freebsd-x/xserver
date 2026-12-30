// Tests for WindowStack — pure logic, no Vulkan calls, no hardware required.
// VkImage is used as an opaque handle (uint64_t on 64-bit); VK_NULL_HANDLE = 0.

#include "xserver/flip_wait.h"
#include "xserver/motion_engine.h"
#include "xserver/window_buttons.h"
#include "xserver/window_cover.h"
#include <stdexcept>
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

// Growing, a window's picture is stretched till its app has drawn it larger; its buttons
// with it, or they were over the app's own beside them.
TEST(WindowButtons, StretchedAsTheirWindowsPictureIs) {
    Window w{};
    w.size_ = {900, 600};
    EXPECT_FLOAT_EQ(stretchOf(w, 1.0f).x, 1.0f);      // nothing drawn yet
    w.frame_w_ = 900; w.frame_h_ = 600;
    EXPECT_FLOAT_EQ(stretchOf(w, 1.0f).x, 1.0f);
    w.frame_w_ = 1800; w.frame_h_ = 1200;
    EXPECT_FLOAT_EQ(stretchOf(w, 2.0f).x, 1.0f);      // two pixels to a point
    EXPECT_FLOAT_EQ(stretchOf(w, 1.0f).x, 0.5f);      // drawn for twice the size already
    EXPECT_FLOAT_EQ(stretchOf(w, 1.0f).y, 0.5f);
    w.frame_w_ = 1799;
    EXPECT_FLOAT_EQ(stretchOf(w, 2.0f).x, 1.0f);      // a rounded pixel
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
    // Drawn a little smaller while it opens (#36); where it is, for input, is its whole size.
    EXPECT_FLOAT_EQ(wins[0].size_.width_,  800.0f * WindowStack::kOpeningScale);
    EXPECT_FLOAT_EQ(wins[0].size_.height_, 600.0f * WindowStack::kOpeningScale);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].size_.width_,  800.0f);
    EXPECT_FLOAT_EQ(stack_.getWindows()[0].size_.height_, 600.0f);
}

TEST_F(WindowStackTest, WhatHangsOnAWindow) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addSubsurface(10, 1, 5, 5);                 // 1's menu
    stack_.addWindow(20, VK_NULL_HANDLE, 300.0f, 200.0f);
    stack_.setToplevelParent(20, 1);                  // 1's dialog
    stack_.addSubsurface(21, 20, 5, 5);               // the dialog's menu
    stack_.addSubsurface(30, 2, 5, 5);                // 2's own
    auto a = stack_.attachedTo(1);
    std::ranges::sort(a);
    EXPECT_EQ(a, (std::vector<uint32_t>{10, 20, 21}));
    EXPECT_EQ(stack_.attachedTo(2), (std::vector<uint32_t>{30}));
    EXPECT_TRUE(stack_.attachedTo(10).empty());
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
    EXPECT_FLOAT_EQ(w.target_scale_,   WindowStack::kMinimizedScale);   // (into its taskbar button)
}

// ── Hit testing ───────────────────────────────────────────────────────────────

TEST_F(WindowStackTest, HitTestInsideTitleBar) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // Title bar is the 28 px strip immediately above position.y_
    auto hit = stack_.hitTest({wx + 50.0f, wy - 10.0f});
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, 1u);
}

TEST_F(WindowStackTest, HitTestMissesContentArea) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // Content area is not a title-bar hit
    EXPECT_FALSE(stack_.hitTest({wx + 100.0f, wy + 100.0f}).has_value());
}

TEST_F(WindowStackTest, HitTestMissesAboveTitleBar) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    // More than 28 px above position.y_ = miss
    EXPECT_FALSE(stack_.hitTest({wx + 100.0f, wy - 30.0f}).has_value());
}

TEST_F(WindowStackTest, BodyHitTestCoversFullArea) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    EXPECT_TRUE(stack_.bodyHitTest({wx + 50.0f,  wy - 10.0f}).has_value()); // title bar
    EXPECT_TRUE(stack_.bodyHitTest({wx + 100.0f, wy + 100.0f}).has_value()); // content
}

TEST_F(WindowStackTest, BodyHitTestMissesOutside) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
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
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto hit = stack_.bodyHitTest({wx + 100.0f, wy + 100.0f});
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(*hit, 2u); // last added = topmost
}

// ── Resize hit testing ────────────────────────────────────────────────────────

TEST_F(WindowStackTest, ResizeHitTestLeftEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto r = stack_.resizeHitTest({wx - 2.0f, wy + 200.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->first, 1u);
    EXPECT_TRUE(r->second & 4u); // left edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestRightEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float ww = wins[0].size_.width_;
    float wy = wins[0].position_.y_;

    auto r = stack_.resizeHitTest({wx + ww + 2.0f, wy + 200.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->second & 8u); // right edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestBottomEdge) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;
    float wh = wins[0].size_.height_;

    auto r = stack_.resizeHitTest({wx + 100.0f, wy + wh + 2.0f});
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->second & 2u); // bottom edge bitmask
}

TEST_F(WindowStackTest, ResizeHitTestCenterMisses) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    EXPECT_FALSE(stack_.resizeHitTest({wx + 100.0f, wy + 100.0f}).has_value());
}

// The edge of a window behind another can't be pulled through the one in front.
TEST_F(WindowStackTest, ResizeHitTestCoveredEdge) {
    stack_.setReduceMotion(true);                           // (drawn where they are: not growing in)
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
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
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

TEST_F(WindowStackTest, ATabInheritsTheGoneOnesPlace) {
    for (const uint32_t id : {1u, 2u, 3u, 4u}) stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto window = [&](uint32_t id) -> const Window& {
        return *std::ranges::find(stack_.getWindows(), id, &Window::surface_id_);
    };
    const auto order = [&] {
        std::vector<uint32_t> ids;
        for (const auto& w : stack_.getWindows()) ids.push_back(w.surface_id_);
        return ids;
    };
    (void)stack_.showTabInPlaceOf(3, 1);        // 1 a tab behind 3; 2 and 4 other windows
    EXPECT_TRUE(stack_.isTabHidden(1));
    EXPECT_FALSE(stack_.isTabHidden(3));
    ASSERT_TRUE(stack_.inheritPlaceOf(1, 3));
    stack_.removeWindow(3);
    EXPECT_EQ(order(), (std::vector<uint32_t>{2, 1, 4}));   // under 4, as it was
    EXPECT_FALSE(window(1).is_minimized_);
    EXPECT_FALSE(stack_.isTabHidden(1));
    (void)stack_.showTabInPlaceOf(4, 1);        // and one after it in the order, minimized
    stack_.minimizeWindow(4);
    ASSERT_TRUE(stack_.inheritPlaceOf(1, 4));
    stack_.removeWindow(4);
    EXPECT_TRUE(window(1).is_minimized_);
    EXPECT_FALSE(stack_.isTabHidden(1));        // (its taskbar button brings it back)
    EXPECT_EQ(window(1).opacity_, 0.0f);
    EXPECT_FALSE(stack_.inheritPlaceOf(1, 99));
}

TEST_F(WindowStackTest, TabsInAnOwnBarAreFound) {
    using Hit = WindowStack::TabHit;
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.getWindowsMutable()[0].position_ = {100.0f, 128.0f};
    stack_.addBarTab(1, {5, {6, 246}, {216, 238}}, true, true, 64);
    EXPECT_EQ(stack_.tabHitTest({120, 140}), std::nullopt);     // no bar of its own
    stack_.setOwnBar(1, 40.0f);                                 // (its frame: 100, 100)
    stack_.addBarTab(1, {5, {6, 246}, {216, 238}}, true, false, 64);
    EXPECT_EQ(stack_.tabHitTest({120, 110}), std::nullopt);     // not all of them yet
    stack_.addBarTab(1, {9, {246, 5000}, {0, 0}}, false, true, 64);
    EXPECT_EQ(stack_.tabHitTest({120, 110}), (Hit{1, 5, false}));
    EXPECT_EQ(stack_.tabHitTest({320, 110}), (Hit{1, 5, true}));
    EXPECT_EQ(stack_.tabHitTest({350, 110}), (Hit{1, 9, false}));   // (it shows no sign)
    EXPECT_FLOAT_EQ(stack_.tabHitTest({350, 110})->from, 246.0f);
    EXPECT_EQ(stack_.tabHitTest({320, 150}), std::nullopt);     // under the bar
    EXPECT_EQ(stack_.tabHitTest({103, 110}), std::nullopt);     // before the first
    EXPECT_EQ(stack_.tabHitTest({880, 110}), std::nullopt);     // the window's buttons, whatever it says
    stack_.addWindow(2, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.getWindowsMutable()[1].position_ = {100.0f, 128.0f};
    EXPECT_EQ(stack_.tabHitTest({320, 110}), std::nullopt);     // another window over it
    stack_.raiseToFocus(1);
    EXPECT_EQ(stack_.tabHitTest({320, 110}), (Hit{1, 5, true}));
    stack_.addBarTab(1, {7, {NAN, 246}, {216, 238}}, true, false, 64);
    stack_.addBarTab(1, {6, {246, 6}, {216, 238}}, false, false, 64);   // (neither is a tab)
    stack_.addBarTab(1, {8, {6, 246}, {216, 238}}, false, false, 1);
    stack_.addBarTab(1, {9, {246, 400}, {370, 392}}, false, true, 1);   // one at most here
    EXPECT_EQ(stack_.tabHitTest({320, 110}), (Hit{1, 8, true}));
    EXPECT_EQ(stack_.tabHitTest({480, 110}), std::nullopt);
    stack_.addBarTab(1, {0, {0, 0}, {0, 0}}, true, true, 64);   // none to tell of
    EXPECT_EQ(stack_.tabHitTest({320, 110}), std::nullopt);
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
    EXPECT_EQ(told[0].height, 1080u - 28u - static_cast<uint32_t>(kDockHeight));   // (its title bar, and the dock)
    EXPECT_TRUE(stack_.takeSizesToTell(now).empty());
    stack_.maximizeWindow(1);   // and back
    stack_.updateSurface(1, VK_NULL_HANDLE, 1920, 1080 - 28 - static_cast<uint32_t>(kDockHeight));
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

TEST_F(WindowStackTest, AMonitorIsRightBesideAScaledScreen) {
    OutputInfo a{}, b{};              // both 1920x1080
    stack_.setOutputLayout({a});
    stack_.setOutputScale(0, 1.25f);  // 1536 wide
    b.x_offset_ = 1920.0f;            // (as a monitor plugged in comes: in pixels)
    stack_.setOutputLayout({a, b});
    EXPECT_FLOAT_EQ(0.0f, stack_.outputLeft(0));
    EXPECT_FLOAT_EQ(1536.0f, stack_.outputLeft(1));
}

TEST_F(WindowStackTest, WindowsOfAMonitorThatGoesComeBack) {
    OutputInfo a{}, b{};
    b.phys_width_ = 2560; b.phys_height_ = 1440;
    stack_.setOutputLayout({a, b});
    for (uint32_t id : {1u, 2u, 3u}) {
        stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
        stack_.setResizes(id);
    }
    for (auto& w : stack_.getWindowsMutable()) {
        if (w.surface_id_ == 1) { w.target_position_ = w.position_ = {100.0f, 200.0f}; continue; }
        w.output_idx_ = 1;
        w.target_position_ = w.position_ = {1920.0f + 300.0f, 400.0f};
        if (w.surface_id_ == 3) { w.target_position_ = {1920.0f + 1900.0f, 1300.0f}; w.target_size_ = {2400.0f, 1300.0f}; }
    }
    stack_.setOutputLayout({a});
    for (const auto& w : stack_.getWindows()) {
        EXPECT_EQ(0u, w.output_idx_);
        const auto& at = w.target_position_;
        if (w.surface_id_ == 1) { EXPECT_FLOAT_EQ(100.0f, at.x_); EXPECT_FLOAT_EQ(200.0f, at.y_); }
        if (w.surface_id_ == 2) { EXPECT_FLOAT_EQ(300.0f, at.x_); EXPECT_FLOAT_EQ(400.0f, at.y_); }
        if (w.surface_id_ == 3) {
            EXPECT_FLOAT_EQ(0.0f, at.x_);
            EXPECT_FLOAT_EQ(1920.0f, w.target_size_.width_);
            EXPECT_LE(at.y_ + w.target_size_.height_, 1080.0f);
        }
    }
    // A maximized one fills the first screen, and has its own place there when it's restored.
    stack_.setOutputLayout({a, b});
    for (auto& w : stack_.getWindowsMutable()) {
        if (w.surface_id_ != 2) continue;
        w.output_idx_ = 1;
        w.is_maximized_ = true;
        w.restore_rect_ = {{1920.0f + 50.0f, 60.0f}, {800.0f, 600.0f}};
        w.target_size_ = {2560.0f, 1400.0f};
    }
    stack_.setOutputLayout({a});
    for (const auto& w : stack_.getWindows()) {
        if (w.surface_id_ != 2) continue;
        EXPECT_FLOAT_EQ(0.0f, w.target_position_.x_);
        EXPECT_FLOAT_EQ(1920.0f, w.target_size_.width_);
        EXPECT_FLOAT_EQ(50.0f, w.restore_rect_.position_.x_);
    }
}

// Super+Shift+Right: maximized stays maximized on the other screen, snapped goes to the
// same half there, and an ordinary one keeps its place and is fitted (a maximized Browser
// came over to the television at its old size, at +50,+78, no longer maximized).
TEST_F(WindowStackTest, AWindowMovedToTheOtherScreenKeepsItsPlace) {
    OutputInfo a{}, b{};
    b.phys_width_ = 2560; b.phys_height_ = 1440;
    stack_.setOutputLayout({a, b});
    const auto& outs = stack_.outputLayout();
    ASSERT_EQ(2u, outs.size());
    const float left = outs[1].x_offset_, wide = outs[1].width_, high = outs[1].height_;
    for (uint32_t id : {1u, 2u, 3u}) {
        stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
        stack_.setResizes(id);
    }
    const auto win = [&](uint32_t id) -> const Window& {
        for (const auto& w : stack_.getWindows()) if (w.surface_id_ == id) return w;
        return stack_.getWindows().front();
    };
    stack_.maximizeWindow(1);
    stack_.snapWindow(2, +1);
    for (auto& w : stack_.getWindowsMutable())
        if (w.surface_id_ == 3) { w.target_position_ = w.position_ = {1500.0f, 300.0f}; w.target_size_ = w.size_ = {1800.0f, 1000.0f}; }
    for (uint32_t id : {1u, 2u, 3u}) stack_.moveWindowToOutput(id, 1);

    const Window& m = win(1);
    EXPECT_EQ(1u, m.output_idx_);
    EXPECT_TRUE(m.is_maximized_);
    EXPECT_FLOAT_EQ(left, m.target_position_.x_);
    EXPECT_FLOAT_EQ(wide, m.target_size_.width_);
    EXPECT_GE(m.restore_rect_.position_.x_, left);              // (restored, on this screen)

    const Window& h = win(2);
    EXPECT_TRUE(h.is_snapped_);
    EXPECT_FLOAT_EQ(left + wide / 2.0f, h.target_position_.x_);  // the right half, here
    EXPECT_FLOAT_EQ(wide / 2.0f, h.target_size_.width_);

    const Window& o = win(3);
    EXPECT_GE(o.target_position_.x_, left);
    EXPECT_LE(o.target_position_.x_ + o.target_size_.width_, left + wide);
    EXPECT_LE(o.target_position_.y_ + o.target_size_.height_, high);

    // And back: maximized on the first screen again.
    stack_.moveWindowToOutput(1, 0);
    EXPECT_TRUE(win(1).is_maximized_);
    EXPECT_FLOAT_EQ(0.0f, win(1).target_position_.x_);
    EXPECT_FLOAT_EQ(outs[0].width_, win(1).target_size_.width_);
}

// Plugged in again (or its socket's wire just let go for a moment, as televisions' do when
// their input is changed): its windows are where they were.
TEST_F(WindowStackTest, WindowsGoBackToAMonitorThatsBack) {
    OutputInfo a{}, b{}, other{};
    a.monitor_ = 11; b.monitor_ = 22; other.monitor_ = 33;
    b.phys_width_ = other.phys_width_ = 2560; b.phys_height_ = other.phys_height_ = 1440;
    stack_.setOutputLayout({a, b});
    for (uint32_t id : {1u, 2u, 3u, 4u, 5u}) {
        stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
        stack_.setResizes(id);
    }
    for (auto& w : stack_.getWindowsMutable()) {
        w.target_position_ = w.position_ = {100.0f, 200.0f};
        if (w.surface_id_ == 1) continue;            // the first screen's own
        w.output_idx_ = 1;
        w.target_position_ = w.position_ = {1920.0f + 1700.0f, 700.0f};
        if (w.surface_id_ == 3) {
            w.is_maximized_ = true;
            w.restore_rect_ = {{1920.0f + 50.0f, 60.0f}, {800.0f, 600.0f}};
        }
        if (w.surface_id_ == 4) w.target_size_ = {2400.0f, 1300.0f};
    }
    const auto find = [&](uint32_t id) -> Window& {
        for (auto& w : stack_.getWindowsMutable()) if (w.surface_id_ == id) return w;
        throw std::out_of_range("no such window");
    };
    stack_.setOutputLayout({a});
    EXPECT_FLOAT_EQ(1920.0f, find(4).target_size_.width_);
    find(5).target_position_.x_ += 40.0f;           // moved by its user meanwhile: it stays
    stack_.setOutputLayout({a, other});             // another monitor: nothing goes there
    for (uint32_t id : {1u, 2u, 3u, 4u, 5u}) EXPECT_EQ(0u, find(id).output_idx_) << id;
    stack_.setOutputLayout({a});
    stack_.setOutputLayout({a, b});
    EXPECT_EQ(0u, find(1).output_idx_);
    EXPECT_EQ(0u, find(5).output_idx_);
    EXPECT_EQ(1u, find(2).output_idx_);
    EXPECT_FLOAT_EQ(1920.0f + 1700.0f, find(2).target_position_.x_);
    EXPECT_FLOAT_EQ(700.0f, find(2).target_position_.y_);
    EXPECT_EQ(1u, find(3).output_idx_);
    EXPECT_FLOAT_EQ(1920.0f, find(3).target_position_.x_);
    EXPECT_FLOAT_EQ(2560.0f, find(3).target_size_.width_);
    EXPECT_FLOAT_EQ(1920.0f + 50.0f, find(3).restore_rect_.position_.x_);
    EXPECT_FLOAT_EQ(2400.0f, find(4).target_size_.width_);
}

// The monitor made the main one is output 0 from then on, and one moved to the left begins
// below 0: each window stays on the screen it's on.
TEST_F(WindowStackTest, WindowsStayOnTheirScreenWhenTheScreensAreArranged) {
    OutputInfo laptop{}, tv{};
    laptop.monitor_ = 11; tv.monitor_ = 22;
    tv.phys_width_ = 2560; tv.phys_height_ = 1440;
    stack_.setOutputLayout({laptop, tv});
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto find = [&](uint32_t id) -> Window& {
        for (auto& w : stack_.getWindowsMutable()) if (w.surface_id_ == id) return w;
        throw std::out_of_range("no such window");
    };
    find(1).target_position_ = find(1).position_ = {100.0f, 200.0f};
    find(2).target_position_ = find(2).position_ = {1920.0f + 300.0f, 200.0f};
    find(2).output_idx_ = 1;
    const auto on = [&](uint32_t id, uint32_t output, float x) {
        EXPECT_EQ(output, find(id).output_idx_) << id;
        EXPECT_FLOAT_EQ(x, find(id).target_position_.x_) << id;
        EXPECT_FLOAT_EQ(x, find(id).position_.x_) << id << ": it doesn't glide there";
        EXPECT_EQ(output, stack_.outputForX(x)) << id;
    };
    stack_.setSecondLeft(true);                         // the monitor on the left
    stack_.setOutputLayout({laptop, tv});
    on(1, 0, 100.0f);
    on(2, 1, -2560.0f + 300.0f);
    EXPECT_EQ(1u, stack_.outputBeside(0, -1));
    EXPECT_EQ(0u, stack_.outputBeside(0, 1));
    EXPECT_EQ(0u, stack_.outputBeside(1, 1));
    EXPECT_EQ(1u, stack_.outputForX(-9000.0f));
    EXPECT_EQ(0u, stack_.outputForX(9000.0f));
    EXPECT_EQ(std::make_pair(-2560.0f, 1439.0f), stack_.keepPointer(-9000, 9000));
    const std::vector<OutputInfo> before = stack_.outputLayout();
    stack_.setOutputLayout({tv, laptop});               // and the main one: the laptop is left of it
    EXPECT_FLOAT_EQ(-1920.0f + 500.0f, stack_.followX(500.0f, before)) << "the pointer stays on the laptop's";
    EXPECT_FLOAT_EQ(10.0f, stack_.followX(-2560.0f + 10.0f, before)) << "and on the monitor";
    on(1, 1, -1920.0f + 100.0f);
    on(2, 0, 300.0f);
    stack_.setSecondLeft(false);
    stack_.setOutputLayout({tv, laptop});
    on(1, 1, 2560.0f + 100.0f);
    on(2, 0, 300.0f);
    EXPECT_EQ(1u, stack_.outputForX(9000.0f));
    EXPECT_EQ(0u, stack_.outputForX(-9000.0f));
    stack_.setOutputLayout({laptop, tv});
    on(1, 0, 100.0f);
    on(2, 1, 1920.0f + 300.0f);
    // Told of their screens' new sizes, as the desktop does: none is put on the first for that.
    for (uint32_t id : {1u, 2u}) { stack_.setScales(id); stack_.setResizes(id); }
    stack_.setOutputLayout({tv, laptop});
    (void)stack_.rescaled();
    on(1, 1, 2560.0f + 100.0f);
    stack_.setSecondLeft(true);
    stack_.setOutputLayout({tv, laptop});
    (void)stack_.rescaled();
    on(1, 1, -1920.0f + 100.0f);
    on(2, 0, 300.0f);
    stack_.setSecondLeft(false);
    stack_.setOutputLayout({laptop, tv});
    (void)stack_.rescaled();
    on(1, 0, 100.0f);
    on(2, 1, 1920.0f + 300.0f);
    stack_.setOutputScale(0, 1.5f);                     // 1280 wide now: the monitor begins there
    on(2, 1, 1280.0f + 300.0f);
}

TEST_F(WindowStackTest, EachMonitorKeepsItsScale) {
    OutputInfo a{}, b{}, c{};
    a.monitor_ = 11; b.monitor_ = 22; c.monitor_ = 33;
    stack_.setOutputLayout({a, b});
    stack_.setOutputScale(0, 1.25f);
    stack_.setOutputScale(1, 2.0f);
    stack_.setOutputLayout({b});                    // the lid shut: the monitor is the first now
    EXPECT_FLOAT_EQ(2.0f, stack_.getOutputScale(0));
    stack_.setOutputLayout({a, c});                 // a new one starts at its own size
    EXPECT_FLOAT_EQ(1.25f, stack_.getOutputScale(0));
    EXPECT_FLOAT_EQ(1.0f, stack_.getOutputScale(1));
    stack_.setOutputLayout({a, b});
    EXPECT_FLOAT_EQ(2.0f, stack_.getOutputScale(1));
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

// ── Workspaces (Super+1..9) ──────────────────────────────────────────────────
static bool shows(const WindowStack& s, uint32_t id) {
    for (const auto& w : s.getWindows()) if (w.surface_id_ == id) return !w.is_minimized_ && w.target_opacity_ > 0.5f;
    return false;
}

TEST_F(WindowStackTest, AWorkspacesWindowsAreThereOnlyOnIt) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400, 300);
    stack_.addWindow(2, VK_NULL_HANDLE, 400, 300);
    stack_.minimizeWindow(1);
    EXPECT_FALSE(stack_.goToDesk(0));                 // (there already)
    EXPECT_FALSE(stack_.goToDesk(9));
    ASSERT_TRUE(stack_.goToDesk(3));
    EXPECT_TRUE(stack_.openWindows().empty());
    EXPECT_FALSE(shows(stack_, 2));
    stack_.addWindow(3, VK_NULL_HANDLE, 400, 300);
    ASSERT_EQ(stack_.openWindows().size(), 1u);
    ASSERT_EQ(stack_.allWindows().size(), 3u);
    EXPECT_EQ(stack_.allWindows()[0]->surface_id_, 3u);   // (this one's first)
    ASSERT_TRUE(stack_.goToDesk(0));
    EXPECT_TRUE(shows(stack_, 2));
    EXPECT_FALSE(shows(stack_, 1));                   // minimized before, minimized still
    EXPECT_FALSE(shows(stack_, 3));
}

TEST_F(WindowStackTest, RaisingAWindowGoesToItsWorkspace) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400, 300);
    stack_.goToDesk(1);
    stack_.addWindow(2, VK_NULL_HANDLE, 400, 300);
    stack_.raiseToFocus(1);
    EXPECT_EQ(stack_.desk(), 0);
    EXPECT_TRUE(shows(stack_, 1));
    EXPECT_FALSE(shows(stack_, 2));
}

TEST_F(WindowStackTest, AWindowMovesToAWorkspaceWithItsDialog) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400, 300);
    stack_.addWindow(2, VK_NULL_HANDLE, 200, 100);
    stack_.setToplevelParent(2, 1);
    stack_.addWindow(3, VK_NULL_HANDLE, 400, 300);
    EXPECT_FALSE(stack_.moveToDesk(1, 0));
    ASSERT_TRUE(stack_.moveToDesk(1, 5));
    EXPECT_FALSE(shows(stack_, 1));
    EXPECT_FALSE(shows(stack_, 2));
    EXPECT_TRUE(shows(stack_, 3));
    stack_.goToDesk(5);
    EXPECT_TRUE(shows(stack_, 1));
    EXPECT_TRUE(shows(stack_, 2));
    EXPECT_FALSE(shows(stack_, 3));
}

// A window that isn't shown yet takes no clicks: they're for the one that's seen there.
TEST_F(WindowStackTest, AWindowHeldBackTakesNoClicks) {
    stack_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    stack_.addWindow(2, VK_NULL_HANDLE, 800, 600);
    const Window& w = *std::ranges::find(stack_.getWindows(), 2u, &Window::surface_id_);
    const xkit::Offset inside{w.position_.x_ + 400, w.position_.y_ + 300}, bar{w.position_.x_ + 200, w.position_.y_ - 5};
    EXPECT_EQ(stack_.bodyHitTest(inside), 2u);
    stack_.holdBack(2);
    EXPECT_EQ(stack_.bodyHitTest(inside), 1u);
    EXPECT_NE(stack_.hitTest(bar), 2u);
    stack_.releaseHold(2);
    EXPECT_EQ(stack_.bodyHitTest(inside), 2u);
}

// A tab opened while another is on its way to the front: behind, not a window of its own.
TEST_F(WindowStackTest, ANewTabCanGoStraightBehind) {
    const auto window = [&](uint32_t id) -> const Window& {
        return *std::ranges::find(stack_.getWindows(), id, &Window::surface_id_);
    };
    stack_.addWindow(1, VK_NULL_HANDLE, 800, 600);
    stack_.addWindow(2, VK_NULL_HANDLE, 400, 300);
    stack_.holdBack(2);
    const auto size = stack_.putTabBehind(2, 1);
    ASSERT_TRUE(size);
    EXPECT_EQ(size->width_, 800.0f);
    EXPECT_TRUE(stack_.isTabHidden(2));
    EXPECT_FALSE(stack_.isTabHidden(1));
    stack_.releaseHold(2);                            // (its wait over: still not shown)
    EXPECT_EQ(window(2).target_opacity_, 0.0f);
    EXPECT_EQ(window(1).target_opacity_, 1.0f);      // (opening, as it was)
    ASSERT_TRUE(stack_.showTabInPlaceOf(2, 1));       // (looked at)
    EXPECT_FALSE(stack_.isTabHidden(2));
    EXPECT_EQ(window(2).opacity_, 1.0f);
    EXPECT_FALSE(stack_.putTabBehind(9, 1));
}

// A dialog, or another tab, that comes while its window is on another workspace is there too.
TEST_F(WindowStackTest, WhatComesToAWindowAwayIsAwayToo) {
    stack_.addWindow(1, VK_NULL_HANDLE, 400, 300);
    stack_.goToDesk(2);
    stack_.addWindow(2, VK_NULL_HANDLE, 200, 100);
    stack_.setToplevelParent(2, 1);
    EXPECT_FALSE(shows(stack_, 2));
    stack_.addWindow(3, VK_NULL_HANDLE, 400, 300);
    ASSERT_TRUE(stack_.showTabInPlaceOf(3, 1));
    EXPECT_FALSE(shows(stack_, 3));
    stack_.goToDesk(0);
    EXPECT_TRUE(shows(stack_, 2));
    EXPECT_TRUE(shows(stack_, 3));
    EXPECT_FALSE(shows(stack_, 1));                   // the tab behind it
}

// The desktop's icons are on every workspace.
TEST_F(WindowStackTest, TheDesktopIsOnEveryWorkspace) {
    stack_.addWindow(997, VK_NULL_HANDLE, 1920, 1080);
    stack_.goToDesk(4);
    EXPECT_TRUE(shows(stack_, 997));
    stack_.raiseToFocus(997);
    EXPECT_EQ(stack_.desk(), 4);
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
    stack_.setToplevelParent(2, 1);
    stack_.setModal(2, true);

    // With its dialog to be answered first, window 1 isn't what's clicked
    const auto& wins = stack_.getWindows();   // (where it is; drawn smaller while it opens)
    float wx = wins[0].position_.x_;
    float wy = wins[0].position_.y_;

    auto hit = stack_.bodyHitTest({wx + 100.0f, wy + 100.0f});
    EXPECT_EQ(2u, hit.value_or(0));
    EXPECT_FALSE(stack_.hitTest({wx + 100.0f, wy - 5.0f}));
}

// Another program's windows are none of its business, nor its own while it's put away.
TEST_F(WindowStackTest, AModalDialogHoldsOnlyItsOwnWindow) {
    stack_.setReduceMotion(true);
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setToplevelParent(2, 1);
    stack_.setModal(2, true);
    stack_.addWindow(3, VK_NULL_HANDLE, 800.0f, 600.0f);
    const auto at = stack_.windowOrigin(3);
    EXPECT_EQ(3u, stack_.bodyHitTest({at.x_ + 100, at.y_ + 100}).value_or(0));
    EXPECT_EQ(3u, stack_.hitTest({at.x_ + 100, at.y_ - 5}).value_or(0));
    stack_.minimizeWindow(1);
    EXPECT_EQ(3u, stack_.bodyHitTest({at.x_ + 100, at.y_ + 100}).value_or(0));
}

// ── Menus and dialogs: what's clicked is what's drawn there ───────────────────

namespace {
std::vector<uint32_t> drawnOf(const WindowStack& ws) {
    std::vector<uint32_t> ids;
    for (const auto& w : ws.getWindowsForOutput(0)) ids.push_back(w.surface_id_);
    return ids;
}
void frame(WindowStack& ws, uint32_t id, uint32_t w, uint32_t h) {
    ws.updateSurface(id, VK_NULL_HANDLE, w, h);
    for (auto& one : ws.getWindowsMutable()) if (one.surface_id_ == id) one.size_ = one.target_size_;
}
}  // namespace

TEST_F(WindowStackTest, AMenuIsClickedWhereItsDrawn) {
    stack_.setReduceMotion(true);
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addSubsurface(2, 1, 700.0f, 100.0f);            // it reaches out of its window
    frame(stack_, 2, 200, 300);
    stack_.addSubsurface(3, 2, 190.0f, 50.0f);             // its submenu
    frame(stack_, 3, 100, 100);
    const auto o = stack_.windowOrigin(1);
    EXPECT_FLOAT_EQ(o.x_ + 700, stack_.windowOrigin(2).x_);
    EXPECT_FLOAT_EQ(o.x_ + 890, stack_.windowOrigin(3).x_);
    EXPECT_FLOAT_EQ(o.y_ + 150, stack_.windowOrigin(3).y_);
    EXPECT_EQ(2u, stack_.bodyHitTest({o.x_ + 850, o.y_ + 200}).value_or(0));
    EXPECT_EQ(3u, stack_.bodyHitTest({o.x_ + 950, o.y_ + 200}).value_or(0));
    EXPECT_EQ(1u, stack_.bodyHitTest({o.x_ + 100, o.y_ + 100}).value_or(0));
    EXPECT_FALSE(stack_.bodyHitTest({705, 105}).value_or(0) == 2u);
    EXPECT_FALSE(stack_.resizeHitTest({o.x_ + 800, o.y_ + 200}));   // over its edge: the menu's
    EXPECT_TRUE(stack_.resizeHitTest({o.x_ + 800, o.y_ + 50}));

    const auto drawn = stack_.getWindowsForOutput(0);
    ASSERT_EQ(3u, drawn.size());                            // the submenu too
    for (const auto& w : drawn) {
        const auto at = stack_.windowOrigin(w.surface_id_);
        EXPECT_NEAR(at.x_, w.position_.x_, 1.0f) << w.surface_id_;
        EXPECT_NEAR(at.y_, w.position_.y_, 1.0f) << w.surface_id_;
    }
}

TEST_F(WindowStackTest, AWindowsPartsStayWithIt) {
    stack_.setReduceMotion(true);
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addSubsurface(2, 1, 10.0f, 10.0f);
    stack_.addWindow(3, VK_NULL_HANDLE, 800.0f, 600.0f);
    EXPECT_EQ((std::vector<uint32_t>{1, 2, 3}), drawnOf(stack_));
    stack_.raiseToFocus(1);                                 // (it went over its own part)
    EXPECT_EQ((std::vector<uint32_t>{3, 1, 2}), drawnOf(stack_));
    stack_.raiseToFocus(3);
    stack_.raiseToFocus(2);                                 // clicked on the part
    EXPECT_EQ((std::vector<uint32_t>{3, 1, 2}), drawnOf(stack_));
    stack_.minimizeWindow(1);
    const auto o = stack_.windowOrigin(2);
    frame(stack_, 2, 100, 100);
    EXPECT_NE(2u, stack_.bodyHitTest({o.x_ + 5, o.y_ + 5}).value_or(0));
}

TEST_F(WindowStackTest, ADialogIsRightOverItsWindow) {
    stack_.setReduceMotion(true);
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.addWindow(2, VK_NULL_HANDLE, 400.0f, 300.0f);
    stack_.setToplevelParent(2, 1);
    stack_.addSubsurface(5, 2, 10.0f, 10.0f);               // the dialog's menu
    frame(stack_, 5, 50, 50);
    const auto o = stack_.windowOrigin(2);
    EXPECT_EQ(5u, stack_.bodyHitTest({o.x_ + 20, o.y_ + 20}).value_or(0));
    stack_.addWindow(3, VK_NULL_HANDLE, 800.0f, 600.0f);
    EXPECT_EQ((std::vector<uint32_t>{1, 2, 5, 3}), drawnOf(stack_));
    EXPECT_EQ(3u, stack_.bodyHitTest({o.x_ + 100, o.y_ + 100}).value_or(0));
    stack_.raiseToFocus(1);
    EXPECT_EQ((std::vector<uint32_t>{3, 1, 2, 5}), drawnOf(stack_));
    EXPECT_EQ(2u, stack_.bodyHitTest({o.x_ + 100, o.y_ + 100}).value_or(0));
}

// (Each other's dialogs, or its own: said wrongly, they're still there.)
TEST_F(WindowStackTest, ParentsInARingAreStillDrawn) {
    for (uint32_t id : {1u, 2u, 3u}) stack_.addWindow(id, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.setToplevelParent(1, 2);
    stack_.setToplevelParent(2, 1);
    stack_.setToplevelParent(3, 3);
    EXPECT_EQ(3u, drawnOf(stack_).size());
    EXPECT_TRUE(stack_.bodyHitTest({960, 540}));
}

// Full screen, over the shell: what hangs on it as well.
TEST_F(WindowStackTest, AFullScreenWindowsMenuIsOverIt) {
    stack_.addShellWindow(999, VK_NULL_HANDLE, 1920, 1080);
    stack_.addWindow(1, VK_NULL_HANDLE, 800.0f, 600.0f);
    stack_.setResizes(1);
    ASSERT_TRUE(stack_.setFullscreen(1, true));
    stack_.addSubsurface(2, 1, 10.0f, 10.0f);
    stack_.setCover(1);
    EXPECT_EQ((std::vector<uint32_t>{999, 1, 2}), drawnOf(stack_));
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
    ws.setReduceMotion(true);                                 // (still from the start: not growing in)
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
    // (Minimized, it goes below the others: the one used last isn't it any more.)
    ASSERT_TRUE(std::find_if(ws.getWindows().begin(), ws.getWindows().end(), [](const auto& w) { return w.surface_id_ == 2u; })->is_minimized_);
    EXPECT_EQ(1u, ws.getWindows().back().surface_id_);
    ws.raiseToFocus(2);
    ASSERT_EQ(2u, ws.getWindows().back().surface_id_);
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

// An outside program's window (the Wayland bridge's): it takes the size it draws, and is
// asked for another. Chromium's full screen did nothing.
namespace {
using Told = fbx::xserver::WindowStack::Told;
std::optional<Told> asked(fbx::xserver::WindowStack& ws) {
    const auto all = ws.takeSizesToTell(std::chrono::steady_clock::now());
    return all.empty() ? std::nullopt : std::optional<Told>{all.front()};
}
// It draws at this size, with a shadow this wide around it.
void draws(fbx::xserver::WindowStack& ws, uint32_t id, int w, int h, int shadow = 0) {
    ws.updateSurface(id, VK_NULL_HANDLE, w + 2 * shadow, h + 2 * shadow);
    ws.setWindowGeometry(id, shadow, shadow, w, h);
}
}  // namespace

TEST(WindowStackOutside, IsAskedToCoverTheScreenAndToGoBack) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.setAsks(1);
    draws(ws, 1, 700, 500, 12);
    const auto at = only(ws, 1).target_position_;
    EXPECT_FALSE(asked(ws));                                  // (nothing to ask yet)
    ASSERT_TRUE(ws.setFullscreen(1, true));
    auto t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(1920u, t->width);
    EXPECT_EQ(1080u, t->height);
    EXPECT_EQ(fbx::shared::kWindowIs | fbx::shared::kIsFullscreen, t->is);
    EXPECT_FALSE(asked(ws));                                  // once
    EXPECT_FLOAT_EQ(724, only(ws, 1).target_size_.width_);    // not stretched meanwhile
    draws(ws, 1, 1920, 1080);
    EXPECT_FLOAT_EQ(1920, only(ws, 1).target_size_.width_);
    EXPECT_FLOAT_EQ(0, only(ws, 1).target_position_.y_);
    ASSERT_TRUE(ws.setFullscreen(1, false));
    t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(700u, t->width);                                // without its shadow
    EXPECT_EQ(500u, t->height);
    EXPECT_EQ(fbx::shared::kWindowIs, t->is);
    EXPECT_FLOAT_EQ(at.x_, only(ws, 1).target_position_.x_);
    EXPECT_FLOAT_EQ(at.y_, only(ws, 1).target_position_.y_);
}

TEST(WindowStackOutside, IsMaximizedOnceAndComesBack) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.setAsks(1);
    draws(ws, 1, 700, 500, 12);
    ws.setMaximized(1, false);                                // (it isn't)
    EXPECT_FALSE(asked(ws));
    ws.setMaximized(1, true);
    ws.setMaximized(1, true);
    auto t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(1920u, t->width);
    EXPECT_EQ(fbx::shared::kWindowIs | fbx::shared::kIsMaximized, t->is);
    const uint32_t under_our_bar = t->height;
    draws(ws, 1, 1920, static_cast<int>(under_our_bar));
    ws.setOwnFrame(1, true);                                  // it draws the title bar now: that much taller
    t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(under_our_bar + static_cast<uint32_t>(fbx::xserver::kTitleBarHeight), t->height);
    EXPECT_FLOAT_EQ(0, only(ws, 1).target_position_.y_);
    ws.setMaximized(1, false);
    t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(700u, t->width);
    EXPECT_EQ(fbx::shared::kWindowIs, t->is);
}

TEST(WindowStackOutside, WithItsOwnFrameHasNoTitleBarOfOurs) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.setAsks(1);
    const auto top = only(ws, 1).target_position_.y_ - only(ws, 1).barAbove();
    ws.setOwnFrame(1, true);
    draws(ws, 1, 700, 500, 12);
    const auto& w = only(ws, 1);
    EXPECT_FLOAT_EQ(top, w.target_position_.y_);              // its top where ours was
    const float x = w.position_.x_, y = w.position_.y_;
    for (float in : {0.0f, 5.0f, 20.0f}) {
        EXPECT_FALSE(ws.hitTest({x + 300, y + in})) << in;
        EXPECT_EQ(1u, ws.bodyHitTest({x + 300, y + in}).value_or(0)) << in;
    }
    EXPECT_FALSE(ws.bodyHitTest({x + 710, y + 100}));         // its shadow isn't it
    EXPECT_TRUE(ws.resizeHitTest({x + 701, y + 100}));        // its edge is
    // Its top edge, dragged by the program: the bottom stays.
    ws.startResize(1, {x + 300, y}, 1);
    (void)ws.updateResize({x + 300, y + 50});
    const auto t = asked(ws);
    ASSERT_TRUE(t);
    EXPECT_EQ(450u, t->height);
    EXPECT_EQ(fbx::shared::kWindowIs | fbx::shared::kIsResizing, t->is);
    EXPECT_FLOAT_EQ(y + 50, only(ws, 1).target_position_.y_);
}

TEST(WindowStackOutside, IsToldWhereItIsForItsMenus) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    EXPECT_TRUE(ws.takePlacesToTell().empty());               // (another kind of window: no need)
    ws.setAsks(1);
    draws(ws, 1, 700, 500, 12);
    auto p = ws.takePlacesToTell();
    ASSERT_EQ(1u, p.size());
    EXPECT_EQ(std::lround(only(ws, 1).target_position_.x_), p[0].at[0]);
    EXPECT_EQ(1920, p[0].at[4]);
    EXPECT_LT(p[0].at[5], 1080);                              // not under the taskbar
    EXPECT_TRUE(ws.takePlacesToTell().empty());               // once
    ASSERT_TRUE(ws.setFullscreen(1, true));
    p = ws.takePlacesToTell();
    ASSERT_EQ(1u, p.size());
    EXPECT_EQ((std::array<int32_t, 6>{0, 0, 0, 0, 1920, 1080}), p[0].at);
}

TEST(WindowStackOutside, AMenuGivenAnotherPlaceIsStillOneMenu) {
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.addSubsurface(2, 1, 10, 10);
    ws.addSubsurface(2, 1, 30, 40);
    EXPECT_EQ(2u, ws.getWindows().size());
    EXPECT_FLOAT_EQ(40, only(ws, 2).sub_y_);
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

TEST(WindowStackSeen, NotOnesMinimizedUnlessTheShellShowsThem) {
    using namespace fbx::xserver;
    using Seen = std::vector<std::pair<uint32_t, bool>>;
    const auto drawn = reinterpret_cast<VkImage>(uintptr_t{1});
    fbx::xserver::WindowStack ws;
    ws.setReduceMotion(true);                                 // (gone at once, no fading)
    ws.addShellWindow(999, drawn, 1920, 1080);
    ws.addWindow(1, drawn, 800, 400);
    ws.addWindow(2, VK_NULL_HANDLE, 800, 400);                // hasn't drawn: let it
    for (int i = 0; i < 3; ++i) MotionEngine::step(0.016f, ws, true);
    EXPECT_EQ(ws.seenWindows(), (Seen{{1, true}}));
    ws.minimizeWindow(1);
    EXPECT_EQ(ws.seenWindows(), (Seen{{1, false}}));
    ws.setPictures({{1, 100, 700, 200, 200}});                // its picture over the taskbar
    EXPECT_EQ(ws.seenWindows(), (Seen{{1, true}}));
    ws.setPictures({});
    ws.addWindow(3, drawn, 800, 400);
    (void)ws.showTabInPlaceOf(3, 1);                          // 1 a tab behind it: told as it's swapped
    EXPECT_EQ(ws.seenWindows(), (Seen{{3, true}}));
}

TEST(WindowStackChanged, AreasOfAllFramesSinceTheLastDrawn) {
    const auto image = reinterpret_cast<VkImage>(uintptr_t{1});
    fbx::xserver::WindowStack ws;
    ws.addWindow(1, image, 800, 600);
    ws.updateSurface(1, image, 800, 600);
    ws.clearDamage();
    const auto areas = [&] { return ws.getWindows().front().damage_areas_.size(); };
    ws.addChanged(1, {0, 0, 10, 10});
    ws.addChanged(1, {700, 500, 10, 10});
    ws.addChanged(1, {5, 5, 0, 10});                          // (none)
    ws.updateSurface(1, image, 800, 600, 0, 0, 710, 510);
    EXPECT_EQ(2u, areas());
    ws.updateSurface(1, image, 800, 600, 300, 300, 5, 5);     // one more, all in one
    EXPECT_EQ(3u, areas());
    ws.clearDamage();
    EXPECT_EQ(0u, areas());
    ws.updateSurface(1, image, 800, 600, 300, 300, 5, 5);     // what was told of went with its frame
    EXPECT_EQ(1u, areas());
    for (int i = 0; i < 40; ++i) ws.updateSurface(1, image, 800, 600, static_cast<float>(i), 0, 5, 5);
    EXPECT_LE(areas(), 32u);                                  // too many: what's around them holds all
    const auto& w = ws.getWindows().front();
    EXPECT_FLOAT_EQ(0, w.damage_pos_.x_);
    EXPECT_FLOAT_EQ(305, w.damage_size_.width_);
}

TEST(WindowCover, AllOfItUnderSolidOnes) {
    using namespace fbx::xserver;
    const auto at = [](uint32_t id, float x, float y, float w, float h) {
        Window n{};
        n.surface_id_ = id;
        n.resizes_ = true;
        n.surface_image_ = reinterpret_cast<VkImage>(uintptr_t{1});
        n.position_ = n.target_position_ = {x, y};
        n.size_ = n.target_size_ = {w, h};
        n.frame_w_ = static_cast<uint32_t>(w);
        n.frame_h_ = static_cast<uint32_t>(h);
        return n;
    };
    const auto covered = [](const std::vector<Window>& all) { return cover::covered(all, 0); };
    const Window below = at(1, 100, 100, 800, 600);
    EXPECT_FALSE(covered({below}));
    EXPECT_TRUE(covered({below, at(2, 100, 100, 800, 600)}));                              // right over it
    EXPECT_FALSE(covered({below, at(2, 101, 100, 800, 600)}));                             // a line of it left
    EXPECT_TRUE(covered({below, at(2, 80, 80, 840, 640)}));
    EXPECT_FALSE(covered({below, at(2, 80, 80, 430, 640)}));                               // half of it
    EXPECT_TRUE(covered({below, at(2, 80, 40, 440, 700), at(3, 500, 40, 440, 700)}));      // two together
    EXPECT_FALSE(covered({below, at(2, 80, 80, 410, 640), at(3, 500, 80, 440, 640)}));     // a gap between them
    // Its corner shows by the round one of the window over it; not if that one's maximized.
    Window corner = at(2, 100 - 1, 100 - 1, 840, 640);
    Window small = at(1, 100, 100, 5, 5);
    small.is_maximized_ = true;                                                            // (square itself)
    EXPECT_FALSE(covered({small, corner}));
    corner.is_maximized_ = true;
    EXPECT_TRUE(covered({small, corner}));
    // What isn't solid, or not all there yet, hides nothing.
    for (const auto change : {+[](Window& w) { w.opacity_ = 0.9f; }, +[](Window& w) { w.target_opacity_ = 0.0f; }, +[](Window& w) { w.scale_ = 0.9f; },
                              +[](Window& w) { w.is_minimized_ = true; }, +[](Window& w) { w.tab_hidden_ = true; }, +[](Window& w) { w.resizes_ = false; },
                              +[](Window& w) { w.is_dragging_ = true; }, +[](Window& w) { w.frame_w_ = 400; }, +[](Window& w) { w.surface_image_ = VK_NULL_HANDLE; },
                              +[](Window& w) { w.output_idx_ = 1; }}) {
        Window over = at(2, 80, 80, 840, 640);
        change(over);
        EXPECT_FALSE(covered({below, over}));
    }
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

// ── Snap layouts, snap assist, snap groups (#38) ─────────────────────────────

namespace fbx::xserver::snap_tests {

namespace sl = fbx::shared::snaps;

TEST(SnapLayouts, ZonesFillTheScreenWithoutGapsOrOverlaps) {
    const sl::Rect area{0, 0, 1921, 1007};             // (odd sizes: thirds don't divide them)
    for (const auto& l : sl::kAll) {
        float covered = 0;
        for (uint8_t z = 0; z < l.count; ++z) {
            const auto r = sl::place(l.zones[z], area);
            covered += r.w * r.h;
            for (uint8_t o = 0; o < l.count; ++o) {
                if (o == z) continue;
                const auto q = sl::place(l.zones[o], area);
                const bool apart = r.x + r.w <= q.x || q.x + q.w <= r.x || r.y + r.h <= q.y || q.y + q.h <= r.y;
                EXPECT_TRUE(apart) << l.name;
            }
        }
        EXPECT_FLOAT_EQ(covered, area.w * area.h) << l.name;
    }
}

TEST(SnapLayouts, NarrowScreensGetFewer) {
    const auto all = sl::fitting(2560), wide = sl::fitting(1920), narrow = sl::fitting(1280);
    EXPECT_TRUE(all & (1u << sl::kMiddle));
    EXPECT_FALSE(wide & (1u << sl::kMiddle));
    EXPECT_TRUE(wide & (1u << sl::kThirds));
    EXPECT_FALSE(narrow & (1u << sl::kThirds));
    for (const uint8_t always : {sl::kHalves, sl::kTwoThirds, sl::kBigLeft, sl::kQuarters}) EXPECT_TRUE(narrow & (1u << always));
}

TEST(SnapLayouts, PanelStaysOnScreenAndFindsItsZones) {
    const sl::Rect screen{0, 0, 1920, 1080.0f - kDockHeight};
    const uint32_t bits = sl::fitting(1920);
    const auto n = sl::shown(bits).size();
    const auto p = sl::panelAt(1900, 28, screen, n);   // under a maximize button at the right edge
    EXPECT_LE(p.x + p.w, 1920.0f - 8.0f);
    EXPECT_GE(p.y, 28.0f);
    const auto low = sl::panelAt(900, 1000, screen, n); // no room below: above it
    EXPECT_LE(low.y + low.h, 1000.0f);
    sl::Spot s{};
    const auto first = sl::tileAt(p, 0);                // "two halves"
    ASSERT_TRUE(sl::spotAt(p, bits, first.x + 5, first.y + 5, s));
    EXPECT_EQ(s.layout, sl::kHalves);
    EXPECT_EQ(s.zone, 0);
    ASSERT_TRUE(sl::spotAt(p, bits, first.x + first.w - 5, first.y + 5, s));
    EXPECT_EQ(s.zone, 1);
    EXPECT_FALSE(sl::spotAt(p, bits, p.x + 2, p.y + 2, s));   // the panel's edge
    EXPECT_EQ(sl::left(sl::kBigLeft, 0b001), (std::vector<uint8_t>{1, 2}));
}

class SnapGroups : public ::testing::Test {
protected:
    WindowStack stack_;
    void open(uint32_t id) {
        stack_.addWindow(id, VK_NULL_HANDLE, 600.0f, 400.0f);
        stack_.setResizes(id);
        stack_.updateSurface(id, VK_NULL_HANDLE, 600, 400);
    }
    void settle() { for (int i = 0; i < 3; ++i) MotionEngine::step(0.016f, stack_, true); }
    const Window& of(uint32_t id) {
        for (const auto& w : stack_.getWindows()) if (w.surface_id_ == id) return w;
        throw std::runtime_error("no such window");
    }
};

TEST_F(SnapGroups, ATileThenSnapAssistFillTheLayout) {
    for (uint32_t id : {1u, 2u, 3u, 4u}) open(id);
    const uint32_t g = stack_.snapIntoZone(1, sl::kBigLeft, 0, 0);
    ASSERT_NE(g, 0u);
    settle();
    EXPECT_FLOAT_EQ(of(1).position_.x_, 0.0f);
    EXPECT_FLOAT_EQ(of(1).size_.width_, 960.0f);
    EXPECT_FLOAT_EQ(of(1).position_.y_ + of(1).size_.height_, 1080.0f - kDockHeight);   // down to the taskbar
    auto a = stack_.assistFor(g);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->zone_, 1);
    EXPECT_FLOAT_EQ(a->frame_.x, 960.0f);
    EXPECT_FLOAT_EQ(a->frame_.h, (1080.0f - kDockHeight) / 2);
    EXPECT_EQ(a->ids_.size(), 3u);                      // the others, not itself
    EXPECT_EQ(std::count(a->ids_.begin(), a->ids_.end(), 1u), 0);
    EXPECT_EQ(stack_.snapIntoZone(4, a->layout_, a->zone_, g), g);
    a = stack_.assistFor(g);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->zone_, 2);
    EXPECT_EQ(stack_.snapIntoZone(2, a->layout_, a->zone_, g), g);
    EXPECT_FALSE(stack_.assistFor(g));                  // full
    EXPECT_EQ(stack_.groupSize(g), 3u);
    EXPECT_EQ(stack_.groupOf(3), 0u);
}

TEST_F(SnapGroups, OnlyWindowsThatTakeTheirSizeAreSnapped) {
    stack_.addWindow(1, VK_NULL_HANDLE, 600.0f, 400.0f);   // (drawn at its own size: stretched)
    EXPECT_EQ(stack_.snapIntoZone(1, sl::kHalves, 0, 0), 0u);
    open(2);
    EXPECT_EQ(stack_.snapIntoZone(2, sl::kHalves, 7, 0), 0u);    // no such zone
    EXPECT_EQ(stack_.snapIntoZone(2, 99, 0, 0), 0u);
    const uint32_t g = stack_.snapIntoZone(2, sl::kHalves, 0, 0);
    EXPECT_NE(g, 0u);
    EXPECT_FALSE(stack_.assistFor(g));                  // nothing could go beside it
}

TEST_F(SnapGroups, MovingMaximizingOrRestoringLeavesTheGroup) {
    for (uint32_t id : {1u, 2u, 3u}) open(id);
    const uint32_t g = stack_.snapIntoZone(1, sl::kQuarters, 0, 0);
    stack_.snapIntoZone(2, sl::kQuarters, 1, g);
    stack_.snapIntoZone(3, sl::kQuarters, 2, g);
    settle();
    stack_.maximizeWindow(3);
    EXPECT_EQ(stack_.groupOf(3), 0u);
    stack_.restoreWindow(2);
    EXPECT_EQ(stack_.groupOf(2), 0u);
    stack_.startDrag(1, {100, 10});
    stack_.updateDrag({300, 200});
    stack_.endDrag();
    EXPECT_EQ(stack_.groupOf(1), 0u);
}

TEST_F(SnapGroups, DraggedToAnEdgeStartsAGroupAndOffersTheRest) {
    for (uint32_t id : {1u, 2u}) open(id);
    stack_.setDragSnaps(true);
    settle();
    const auto& w = of(1);
    stack_.startDrag(1, {w.position_.x_ + 100, w.position_.y_ - 10});
    stack_.updateDrag({300, 300});
    stack_.updateDrag({0, 500});                        // the left edge
    stack_.endDrag();
    EXPECT_EQ(stack_.takeLastSnapped(), 1u);
    EXPECT_EQ(stack_.takeLastSnapped(), 0u);            // once
    const auto a = stack_.assistFor(stack_.groupOf(1));
    ASSERT_TRUE(a);
    EXPECT_EQ(a->layout_, sl::kHalves);
    EXPECT_EQ(a->zone_, 1);
    EXPECT_EQ(a->ids_, std::vector<uint32_t>{2u});
}

TEST_F(SnapGroups, DragSnappingCanBeSwitchedOff) {
    open(1);
    stack_.setDragSnaps(false);
    settle();
    const auto& w = of(1);
    stack_.startDrag(1, {w.position_.x_ + 100, w.position_.y_ - 10});
    stack_.updateDrag({300, 300});
    stack_.updateDrag({0, 500});
    EXPECT_FALSE(stack_.landing());
    stack_.endDrag();
    EXPECT_EQ(stack_.takeLastSnapped(), 0u);
}

TEST_F(SnapGroups, TheLineBetweenThemMovesForBoth) {
    for (uint32_t id : {1u, 2u, 3u}) open(id);
    const uint32_t g = stack_.snapIntoZone(1, sl::kBigLeft, 0, 0);
    stack_.snapIntoZone(2, sl::kBigLeft, 1, g);
    stack_.snapIntoZone(3, sl::kBigLeft, 2, g);
    settle();
    stack_.startResize(1, {960, 500}, 8);               // its right edge
    (void)stack_.updateResize({1160, 500});
    stack_.endResize();
    settle();
    EXPECT_FLOAT_EQ(of(1).size_.width_, 1160.0f);
    for (uint32_t id : {2u, 3u}) {
        EXPECT_FLOAT_EQ(of(id).position_.x_, 1160.0f);
        EXPECT_FLOAT_EQ(of(id).size_.width_, 760.0f);
    }
    // The line between the two on the right: the lower one's top follows.
    const float line = of(2).position_.y_ + of(2).size_.height_;
    stack_.startResize(2, {1500, line}, 2);
    (void)stack_.updateResize({1500, line - 100});
    stack_.endResize();
    settle();
    EXPECT_FLOAT_EQ(of(3).position_.y_ - of(3).barAbove(), line - 100);
    EXPECT_FLOAT_EQ(of(3).position_.y_ + of(3).size_.height_, 1080.0f - kDockHeight);
    // Not past what the other can shrink to.
    stack_.startResize(1, {1160, 500}, 8);
    (void)stack_.updateResize({1900, 500});
    stack_.endResize();
    settle();
    EXPECT_FLOAT_EQ(of(2).size_.width_, 320.0f);
    EXPECT_FLOAT_EQ(of(1).size_.width_, 1920.0f - 320.0f);
}

TEST_F(SnapGroups, ResizingAloneWhenSwitchedOff) {
    for (uint32_t id : {1u, 2u}) open(id);
    stack_.setResizeTogether(false);
    const uint32_t g = stack_.snapIntoZone(1, sl::kHalves, 0, 0);
    stack_.snapIntoZone(2, sl::kHalves, 1, g);
    settle();
    stack_.startResize(1, {960, 500}, 8);
    (void)stack_.updateResize({860, 500});
    stack_.endResize();
    settle();
    EXPECT_FLOAT_EQ(of(1).size_.width_, 860.0f);
    EXPECT_FLOAT_EQ(of(2).position_.x_, 960.0f);
}

TEST_F(SnapGroups, RaisingTheGroupBringsAllBack) {
    for (uint32_t id : {1u, 2u, 3u}) open(id);
    const uint32_t g = stack_.snapIntoZone(1, sl::kHalves, 0, 0);
    stack_.snapIntoZone(2, sl::kHalves, 1, g);
    stack_.minimizeWindow(1);
    stack_.raiseToFocus(3);
    stack_.raiseGroup(2);
    const auto& wins = stack_.getWindows();
    ASSERT_EQ(wins.size(), 3u);
    EXPECT_EQ(wins[2].surface_id_, 2u);                 // the one clicked in front,
    EXPECT_EQ(wins[1].surface_id_, 1u);                 // the other just behind,
    EXPECT_FALSE(wins[1].is_minimized_);                // back from the taskbar
    EXPECT_EQ(wins[0].surface_id_, 3u);
}

}  // namespace fbx::xserver::snap_tests

// #39: the desktop's icons (997) are under every window and the shell, over the wallpaper,
// and no window's hit test or list counts them.
TEST(WindowStackDesktop, UnderTheWindowsAndTheShell) {
    fbx::xserver::WindowStack ws;
    ws.setReduceMotion(true);
    ws.addShellWindow(999, VK_NULL_HANDLE, 1920, 1080);
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.addShellWindow(997, VK_NULL_HANDLE, 1920, 1080);
    ws.addWindow(2, VK_NULL_HANDLE, 800, 600);
    std::vector<uint32_t> ids;
    for (const auto& w : ws.getWindowsForOutput(0)) ids.push_back(w.surface_id_);
    ASSERT_EQ(4u, ids.size());
    EXPECT_EQ(997u, ids.front());
    EXPECT_EQ(999u, ids.back());
    EXPECT_FALSE(ws.bodyHitTest({5, 5}).has_value() && *ws.bodyHitTest({5, 5}) == 997u);
    ws.minimizeWindow(997);
    for (const auto& w : ws.getWindowsForOutput(0))
        if (w.surface_id_ == 997u) EXPECT_FALSE(w.is_minimized_);
}

// #39: the desktop's popups are drawn again over the windows (and under the shell and the
// lock screen), only where they are, kept inside the desktop, and gone with the desktop.
TEST(WindowStackDesktop, PopupsAreLiftedOverTheWindows) {
    fbx::xserver::WindowStack ws;
    ws.setReduceMotion(true);
    ws.addShellWindow(999, VK_NULL_HANDLE, 1920, 1080);
    ws.addShellWindow(998, VK_NULL_HANDLE, 1920, 1080);
    ws.addShellWindow(997, VK_NULL_HANDLE, 1920, 1080);
    ws.addWindow(1, VK_NULL_HANDLE, 800, 600);
    ws.setLifts({{700, 420, 180, 600}, {1900, 1000, 100, 200}, {5000, 5000, 10, 10}});
    ASSERT_EQ(2u, ws.lifts().size());                          // (the one off it is dropped)
    EXPECT_FLOAT_EQ(20, ws.lifts()[1].w_);                     // kept inside the desktop
    EXPECT_FLOAT_EQ(80, ws.lifts()[1].h_);
    EXPECT_TRUE(ws.lifted({750, 500}));
    EXPECT_FALSE(ws.lifted({650, 500}));
    std::vector<uint32_t> ids;
    std::vector<float> clips;
    for (const auto& w : ws.getWindowsForOutput(0)) { ids.push_back(w.surface_id_); clips.push_back(w.clip_w_); }
    ASSERT_EQ(6u, ids.size());
    EXPECT_EQ(997u, ids[0]);
    EXPECT_EQ(0.0f, clips[0]);                                 // the desktop itself, all of it
    EXPECT_EQ(1u, ids[1]);                                     // the window
    EXPECT_NE(997u, ids[2]);                                   // then the two lifted parts
    EXPECT_FLOAT_EQ(180, clips[2]);
    EXPECT_FLOAT_EQ(20, clips[3]);
    EXPECT_EQ(999u, ids[4]);                                   // under the shell
    EXPECT_EQ(998u, ids[5]);                                   // and the lock screen
    ws.dropLifts();                                            // something else is used: under the windows
    EXPECT_TRUE(ws.lifts().empty());
    EXPECT_FALSE(ws.lifted({750, 500}));
    EXPECT_TRUE(ws.droppedAt({750, 500}));                     // but known, for one that stays
    EXPECT_FALSE(ws.droppedAt({650, 500}));
    ws.liftAgain();
    EXPECT_TRUE(ws.lifted({750, 500}));
    EXPECT_FALSE(ws.droppedAt({750, 500}));
    ws.dropLifts();
    ws.setLifts({});
    EXPECT_FALSE(ws.lifted({750, 500}));
    EXPECT_FALSE(ws.droppedAt({750, 500}));
    ws.setLifts({{700, 420, 180, 600}});
    ws.removeWindow(997);                                      // the desktop went: so did they
    EXPECT_TRUE(ws.lifts().empty());
    fbx::xserver::WindowStack none;                            // no desktop: nothing to lift
    none.setLifts({{0, 0, 10, 10}});
    EXPECT_TRUE(none.lifts().empty());
}

// ── The next frame, once every screen shows the last ────────────────────────

TEST(FlipWait, TheNextFrameWaitsForEveryScreen) {
    using namespace std::chrono_literals;
    fbx::xserver::FlipWait w;
    const auto t = fbx::xserver::FlipWait::Clock::now();
    EXPECT_FALSE(w.any());
    w.sent(0, t);
    w.sent(1, t + 1ms);
    *w.flag(0) = false;                 // the first shows it
    EXPECT_TRUE(w.any());               // (a frame now was refused by the second)
    *w.flag(1) = false;
    EXPECT_FALSE(w.any());
    EXPECT_EQ(9ms, w.waited(t + 10ms));
}

TEST(FlipWait, AScreenWithNothingNewIsNotWaitedFor) {
    fbx::xserver::FlipWait w;
    w.sent(0);
    *w.flag(0) = false;
    EXPECT_FALSE(w.any());
}

TEST(FlipWait, OnePulledOutIsForgotten) {
    fbx::xserver::FlipWait w;
    w.sent(1);
    w.forget();
    EXPECT_FALSE(w.any());
    EXPECT_EQ(nullptr, w.flag(fbx::xserver::FlipWait::kMost));
    w.sent(fbx::xserver::FlipWait::kMost);   // (nothing to keep it in: never waited for)
    EXPECT_FALSE(w.any());
}

namespace fbx::xserver::testing {

TEST_F(WindowStackTest, ThePointerGoesOnToTheMonitorButNotWhileLocked) {
    OutputInfo a{}, b{};
    b.phys_width_ = 2560; b.phys_height_ = 1440;
    stack_.setOutputLayout({a, b});
    EXPECT_EQ(std::make_pair(2500.0f, 1400.0f), stack_.keepPointer(2500, 1400));
    EXPECT_EQ(std::make_pair(1919.0f, 1079.0f), stack_.keepPointer(2500, 1400, true));
    stack_.setOutputScale(0, 1.25f);   // the laptop's 1536 wide: the monitor begins there
    EXPECT_EQ(std::make_pair(1600.0f, 1300.0f), stack_.keepPointer(1600, 1300));
}

TEST_F(WindowStackTest, TheSecondTaskbarIsAlongTheMonitorsBottom) {
    constexpr uint32_t kBar = WindowStack::kSecondBarId;
    OutputInfo a{}, b{};
    stack_.setOutputLayout({a});
    EXPECT_FALSE(stack_.secondBar()) << "one screen, one taskbar";
    stack_.addShellWindow(kBar, VK_NULL_HANDLE, 1920.0f, kDockHeight);
    const auto bar = [&]() -> const Window& {
        for (const auto& w : stack_.getWindows()) if (w.surface_id_ == kBar) return w;
        static Window none{};
        return none;
    };
    EXPECT_LT(bar().position_.x_, -10000.0f) << "out of sight";
    EXPECT_FALSE(stack_.onSecondBar({100.0f, 1050.0f}));

    b.phys_width_ = 2560; b.phys_height_ = 1440;
    b.x_offset_ = 1920.0f;
    stack_.setOutputLayout({a, b});
    ASSERT_TRUE(stack_.secondBar());
    EXPECT_FLOAT_EQ(1920.0f, bar().position_.x_);
    EXPECT_FLOAT_EQ(1440.0f - kDockHeight, bar().position_.y_);
    EXPECT_FLOAT_EQ(2560.0f, bar().size_.width_);
    EXPECT_FLOAT_EQ(kDockHeight, bar().size_.height_);
    EXPECT_FLOAT_EQ(1.0f, bar().opacity_);
    EXPECT_TRUE(stack_.onSecondBar({1930.0f, 1430.0f}));
    EXPECT_FALSE(stack_.onSecondBar({1930.0f, 1300.0f})) << "above it: the monitor's windows";
    EXPECT_FALSE(stack_.onSecondBar({100.0f, 1050.0f})) << "the first screen's own taskbar";

    // Arranged to the left: it goes along with the monitor.
    b.x_offset_ = -2560.0f;
    stack_.setOutputLayout({a, b});
    EXPECT_FLOAT_EQ(stack_.outputLeft(1), bar().position_.x_);
    EXPECT_TRUE(stack_.onSecondBar({stack_.outputLeft(1) + 5.0f, 1430.0f}));

    // Rescaling the first screen leaves its size alone.
    for (const auto& told : stack_.rescaled()) EXPECT_NE(kBar, told.surface_id);
    EXPECT_FLOAT_EQ(2560.0f, bar().size_.width_);

    // Unplugged: out of sight again; it isn't a window in the window list.
    stack_.setOutputLayout({a});
    EXPECT_FALSE(stack_.secondBar());
    EXPECT_LT(bar().position_.x_, -10000.0f);
    for (const Window* w : stack_.allWindows()) EXPECT_NE(kBar, w->surface_id_);
}

// A dialog of a Wayland program is offered a large size, and draws itself small.
TEST_F(WindowStackTest, ADialogIsInTheMiddleOfItsWindowAtTheSizeItDraws) {
    const auto image = [](uintptr_t n) { return reinterpret_cast<VkImage>(n); };
    const auto at = [&](uint32_t id) { for (const Window& w : stack_.getWindows()) if (w.surface_id_ == id) return w.target_position_; return xkit::Offset{-1, -1}; };
    OutputInfo a;
    stack_.setOutputLayout({a});
    stack_.addWindow(1, VK_NULL_HANDLE, 1200, 820);
    stack_.updateSurface(1, image(1), 700, 500);
    const auto win = at(1);
    stack_.addWindow(2, VK_NULL_HANDLE, 1200, 820);
    stack_.setToplevelParent(2, 1);
    stack_.updateSurface(2, image(2), 300, 200);
    EXPECT_FLOAT_EQ(at(2).x_, win.x_ + 200);
    EXPECT_FLOAT_EQ(at(2).y_, win.y_ + 150);
    // Only its first picture: it stays where it was moved to.
    stack_.updateSurface(2, image(3), 400, 300);
    EXPECT_FLOAT_EQ(at(2).x_, win.x_ + 200);
    // One taller than the screen has its title bar on it.
    stack_.addWindow(3, VK_NULL_HANDLE, 1200, 820);
    stack_.setToplevelParent(3, 1);
    stack_.updateSurface(3, image(4), 300, 2000);
    EXPECT_FLOAT_EQ(at(3).y_, kTitleBarHeight);
}

}  // namespace fbx::xserver::testing
