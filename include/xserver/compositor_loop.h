#pragma once

// The parts of the compositor's event loop, out of main(): input routing,
// client connections, and the frame loop. main() sets up the devices, fills a
// CompositorContext and registers these with the event loop; the shared
// state they use is compositor_state.h.

#include "shared/protocol.h"
#include "xserver/compositor_state.h"
#include "xserver/window_buttons.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace fbx::xserver {
class EventLoop;
class VulkanCompositor;
class DrmDevice;
class ISeatManager;
class InputManager;
}

namespace fbx::xserver::compositor {

// What main() set up, for the loop's parts. Lives as long as main() (the
// event loop's callbacks refer to it). Fixed once the loop starts.
struct CompositorContext {
    std::shared_ptr<EventLoop> loop;
    std::shared_ptr<VulkanCompositor> comp;
    DrmDevice* drm_ptr = nullptr;      // null: headless or no display
    ISeatManager* seat = nullptr;
    InputManager* input = nullptr;     // null: no input devices
    uint32_t screen_w = 0;
    uint32_t screen_h = 0;
    bool headless = false;
    int master_fd = -1;                // the XBus socket clients connect to
    float last_cursor_x = 0;           // where the frame loop last drew the cursor
    float last_cursor_y = 0;
    bool tick_waits = false;           // a tick found the last frame not shown yet
};

// compositor_input.cc
void handleInput(CompositorContext& c, shared::InputMessage& msg);
void closeWindow(uint32_t id);      // as its title bar's buttons
void minimizeWindow(uint32_t id);
// What an outside program asks of its own window (protocol.h's WindowAsk).
void windowAsked(uint32_t id, shared::WindowAsk what) noexcept;
// The Wayland bridge, told which of its windows the keyboard is with now.
void tellKeyboardOver() noexcept;
void windowAskedToResize(uint32_t id, uint32_t edges) noexcept;
// Another workspace in view (0 the first), with this window if it isn't 0.
void goToWorkspace(uint32_t workspace, uint32_t with);
void endSwitcher();                 // Alt+Tab, without going anywhere
void assistantListen();             // Super+H, a headset's button: the shell opens it listening
void processPointerMotion(CompositorContext& c) noexcept;
// The pointer held by an app's window (ShellOpcode::PointerHold): asked for or let go, and
// told how it is; and whose it is (0: nobody's; let go here when it no longer may be).
void holdPointer(uint32_t surface, bool on) noexcept;
uint32_t pointerHeldBy() noexcept;

// The window a surface is in: its own, or for a menu or another part of one, that one.
uint32_t windowHolding(uint32_t surface) noexcept;

// Lights the title button under the pointer: after it moves, and before each frame, as
// windows come and go under a pointer that's still. Returns that button.
TitleButton updateHoveredButton(CompositorContext& c, bool resizing = false) noexcept;
// compositor_clients.cc: a client connecting on master_fd.
void acceptClient(CompositorContext& c);
// compositor_frames.cc
void showFrames(CompositorContext& c, size_t num_outputs, bool& nothing_new);
void gpuStopped();
// A held key's repeats, and slow keys held long enough, as if typed. By the frame timer only:
// once a round, with all that waited read in between (HeldForSure).
void typeHeldKeys(CompositorContext& c);
void renderTick(CompositorContext& c);
void displayEvent(CompositorContext& c);
// compositor_snap.cc: snap layouts, snap assist and snap groups (#38).
bool snapSetting(const char* name);                     // Settings > Multitasking: on unless off
void snapTick(CompositorContext& c);                    // before each frame
void snapLayoutsByKeys();                               // Super+Z, for the window in use
void snapPlaced(const shared::SnapPlace& p);            // the shell: a tile, or a window in snap assist
void snapPressedElsewhere();                            // a press off the shell's popups: they go
void dropDesktopLifts();                                // a press or the keyboard elsewhere: the desktop's popups go (#39)

}  // namespace fbx::xserver::compositor
