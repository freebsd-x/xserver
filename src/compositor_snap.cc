// Snap layouts, snap assist and snap groups (#38), the compositor's part: when the panel
// of layouts is up and for which window, what snap assist offers, and where a window
// chosen goes. The shell draws the panel and the pictures; shared/snap_layouts.h places
// both, so the compositor knows where the panel is without being told.
#include "xserver/compositor_loop.h"
#include "xserver/config_service.h"
#include "xserver/vulkan_compositor.h"
#include "xserver/window_buttons.h"
#include "shared/snap_layouts.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>

namespace fbx::xserver {
bool SendToShell(const shared::XBusMessage&);                    // xbus_dispatcher.cc
extern void (*g_snap_placed)(const shared::SnapPlace&);
}

namespace fbx::xserver::compositor {

namespace {

using Clock = std::chrono::steady_clock;
namespace snaps = fbx::shared::snaps;
using namespace std::chrono_literals;

template <typename T>
void tell(shared::ShellOpcode op, const T& what) {
    shared::XBusMessage m{};
    static_assert(sizeof(T) <= sizeof(m.payload_));
    std::strncpy(m.service_name_, "com.freebsdx.Shell", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &what, sizeof(what));
    (void)SendToShell(m);
}

int16_t whole(float v) { return static_cast<int16_t>(std::clamp(v, -32000.0f, 32000.0f)); }

struct Panel {
    uint32_t for_ = 0;                  // whose window; 0: not up
    snaps::Rect at{};                   // where it is
    bool by_keys = false;               // Super+Z: up till a choice, Esc or a click elsewhere
    Clock::time_point away{};           // since when the pointer's been off it and the button
};
Panel g_panel;
uint32_t g_hovering = 0;                // the maximize button the pointer's on, and since when
Clock::time_point g_since{};
uint32_t g_assist = 0;                  // the group snap assist is up for

const Window* windowOf(uint32_t id) {
    for (const auto& w : window_stack.getWindows()) if (w.surface_id_ == id) return &w;
    return nullptr;
}
// Only a window that draws at the size it's told is put in a zone (another would be stretched).
bool snappable(const Window* w) {
    return w && w->resizes_ && w->toplevel_parent_id_ == 0 && !w->is_subsurface_ && !w->is_shell_ && w->layer_ < 0 && !w->is_minimized_;
}

void hidePanel() {
    if (!g_panel.for_) return;
    g_panel = {};
    tell(shared::ShellOpcode::SnapPanel, shared::SnapPanel{});
}

void showPanel(uint32_t id, bool by_keys) {
    const Window* w = windowOf(id);
    if (!snappable(w)) return;
    const snaps::Rect area = window_stack.areaOf(id);
    const float fw = frameWidth(*w);
    const float x = w->position_.x_ + buttonX(TitleButton::Maximize, fw) + buttonWidth(fw) * 0.5f;
    const float y = w->position_.y_ - w->barAbove() + w->barHeight();
    shared::SnapPanel p{};
    p.surface_id_ = id;
    p.anchor_x_ = whole(x);
    p.anchor_y_ = whole(y);
    p.area_x_ = whole(area.x);
    p.area_y_ = whole(area.y);
    p.area_w_ = whole(area.w);
    p.area_h_ = whole(area.h);
    p.layouts_ = snaps::fitting(area.w);
    p.by_keys_ = by_keys ? 1u : 0u;
    // (Where the shell puts it, from the same numbers.)
    g_panel = {id, snaps::panelAt(p.anchor_x_, p.anchor_y_, {static_cast<float>(p.area_x_), static_cast<float>(p.area_y_),
               static_cast<float>(p.area_w_), static_cast<float>(p.area_h_)}, snaps::shown(p.layouts_).size()), by_keys, {}};
    tell(shared::ShellOpcode::SnapPanel, p);
}

void endAssist() {
    if (!g_assist) return;
    g_assist = 0;
    tell(shared::ShellOpcode::SnapAssist, shared::SnapAssist{});
}

// What could fill the next zone a group has left; over, where nothing.
void offerAssist(uint32_t group) {
    const auto a = snapSetting("assist") ? window_stack.assistFor(group) : std::nullopt;
    if (!a) { endAssist(); return; }
    shared::SnapAssist m{};
    m.group_ = a->group_;
    m.layout_ = a->layout_;
    m.zone_ = a->zone_;
    m.x_ = whole(a->frame_.x);
    m.y_ = whole(a->frame_.y);
    m.w_ = whole(a->frame_.w);
    m.h_ = whole(a->frame_.h);
    m.count_ = static_cast<uint8_t>(std::min(a->ids_.size(), std::size(m.ids_)));
    std::copy_n(a->ids_.begin(), m.count_, m.ids_);
    g_assist = group;
    tell(shared::ShellOpcode::SnapAssist, m);
}

[[maybe_unused]] const bool g_hooked = (g_snap_placed = &snapPlaced, true);

}  // namespace

bool snapSetting(const char* name) { return ConfigService::get(std::string("snap.") + name, "1") != "0"; }

void snapTick(CompositorContext& c) {
    const auto now = Clock::now();
    {   // Settings > Multitasking, looked at now and then.
        static Clock::time_point looked{};
        if (now - looked > 1s) {
            looked = now;
            window_stack.setDragSnaps(snapSetting("drag"));
            window_stack.setResizeTogether(snapSetting("together"));
        }
    }
    // Snapped by dragging or with the keyboard: what could go beside it.
    if (const uint32_t id = window_stack.takeLastSnapped()) offerAssist(window_stack.groupOf(id));
    if (g_assist && window_stack.groupSize(g_assist) == 0) endAssist();      // (all of it closed or moved)
    if (!c.comp) return;

    const auto [id, button] = c.comp->hoveredButton();
    const bool on_max = id && button == TitleButton::Maximize;
    if (g_panel.for_) {
        if (!snappable(windowOf(g_panel.for_))) { hidePanel(); return; }
        if (g_panel.by_keys) return;
        const bool over = (on_max && id == g_panel.for_) ||
                          (cursor_x >= g_panel.at.x && cursor_y >= g_panel.at.y && cursor_x < g_panel.at.x + g_panel.at.w && cursor_y < g_panel.at.y + g_panel.at.h);
        if (over) g_panel.away = {};
        else if (g_panel.away == Clock::time_point{}) g_panel.away = now;
        else if (now - g_panel.away > 300ms) hidePanel();
        return;
    }
    if (!on_max || window_stack.isDragging()) { g_hovering = 0; return; }
    if (id != g_hovering) { g_hovering = id; g_since = now; return; }
    if (now - g_since >= 500ms && snapSetting("layouts")) {
        showPanel(id, false);
        g_hovering = 0;
    }
}

void snapPressedElsewhere() {
    hidePanel();
    endAssist();
}

void snapLayoutsByKeys() {
    if (g_panel.for_ == windowHolding(focused_surface)) { hidePanel(); return; }
    if (focused_surface != 999u && focused_surface != 998u && snapSetting("layouts")) showPanel(windowHolding(focused_surface), true);
}

void snapPlaced(const shared::SnapPlace& p) {
    if (!p.surface_id_) { g_panel = {}; g_assist = 0; return; }     // put away (Esc, a click elsewhere)
    const bool from_panel = p.surface_id_ == g_panel.for_ && p.group_ == 0;
    const bool from_assist = g_assist && p.group_ == g_assist;
    if (!from_panel && !from_assist) return;                         // only what was offered
    if (from_panel) g_panel = {};                                    // (the shell put it away)
    const uint32_t group = window_stack.snapIntoZone(p.surface_id_, p.layout_, p.zone_, from_assist ? p.group_ : 0);
    if (!group) { endAssist(); return; }
    window_stack.raiseToFocus(p.surface_id_);
    focused_surface = p.surface_id_;
    g_scene_dirty = true;
    offerAssist(group);                                              // the next zone left, or it's over
}

}  // namespace fbx::xserver::compositor
