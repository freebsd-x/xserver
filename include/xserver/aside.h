#pragma once

#include "shared/aside.h"

// aside(work): work off the event loop, which never ends the desktop for want of a thread.
namespace fbx::xserver {
using fbx::Aside;
using fbx::aside;
using fbx::theAside;
}  // namespace fbx::xserver
