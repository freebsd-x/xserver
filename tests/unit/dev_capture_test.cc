// fbx-screenshot's permission (xserver/dev_capture.h): off until turned on, never
// from a sandbox, never of the lock or login screen.

#include "xserver/dev_capture.h"
#include <gtest/gtest.h>

namespace fbx::xserver::devcapture {
namespace {

TEST(DevCaptureTest, OnlyWhenTurnedOnOutsideASandboxOfAnOrdinaryScreen) {
    EXPECT_EQ(decide(true, false, false), Answer::Capture);
    EXPECT_EQ(decide(false, false, false), Answer::Off);         // the default
    EXPECT_EQ(decide(true, true, false), Answer::Sandboxed);     // an app's, run in its sandbox
    EXPECT_EQ(decide(false, true, false), Answer::Sandboxed);
    EXPECT_EQ(decide(true, false, true), Answer::Secure);        // locked, or at the greeter
}

TEST(DevCaptureTest, EachRefusalSaysWhy) {
    for (Answer a : {Answer::Off, Answer::Sandboxed, Answer::Secure}) EXPECT_FALSE(why(a).empty());
    EXPECT_NE(why(Answer::Off).find("Developer access"), std::string_view::npos);
    EXPECT_TRUE(why(Answer::Capture).empty());
}

}  // namespace
}  // namespace fbx::xserver::devcapture
