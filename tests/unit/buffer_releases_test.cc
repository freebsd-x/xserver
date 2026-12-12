#include "xserver/buffer_releases.h"
#include <gtest/gtest.h>

using fbx::xserver::BufferReleases;

// Only a client that asked hears of releases.
TEST(BufferReleases, OnlyForClientsThatAsk) {
    BufferReleases r;
    r.switchedOff(7, 0, false);
    EXPECT_TRUE(r.take().empty());
    r.want(7);
    r.switchedOff(7, 0, false);
    const auto out = r.take();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].surface, 7u);
    EXPECT_EQ(out[0].index, 0u);
    EXPECT_TRUE(r.take().empty());   // sent once
}

// With nothing in flight, a release goes out at once. With a frame in flight, it waits
// for that frame to be done.
TEST(BufferReleases, InFlightFrameWaits) {
    BufferReleases r;
    r.want(7);
    r.switchedOff(7, 1, true);
    EXPECT_TRUE(r.take().empty());
    EXPECT_EQ(r.waiting(), 1u);
    r.frameDone();
    const auto out = r.take();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].index, 1u);
    EXPECT_EQ(r.waiting(), 0u);
}

// A resized window's new buffers: what waited for the old ones is dropped, others stay.
TEST(BufferReleases, NewBuffersDropWhatWaited) {
    BufferReleases r;
    r.want(7);
    r.want(8);
    r.switchedOff(7, 0, true);
    r.switchedOff(8, 0, true);
    r.drop(7);
    r.frameDone();
    const auto out = r.take();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].surface, 8u);
    r.switchedOff(7, 3, false);   // the new pair's still wanted
    EXPECT_EQ(r.take().size(), 1u);
}

// A closed surface: nothing more is sent for it, even if its id comes back.
TEST(BufferReleases, ClosedSurfaceForgotten) {
    BufferReleases r;
    r.want(7);
    r.switchedOff(7, 0, false);
    r.switchedOff(7, 1, true);
    r.forget(7);
    r.frameDone();
    EXPECT_TRUE(r.take().empty());
    r.switchedOff(7, 0, false);
    EXPECT_TRUE(r.take().empty());
}
