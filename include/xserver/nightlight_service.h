#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <array>
#include <functional>

namespace fbx::xserver {

// com.freebsdx.NightLight — warm-tint toggle (GetState / Set* → persist +
// StateChanged broadcast). The tint is applied as a diagonal colour matrix via the
// hook installed by init() (reusing the DRM CTM path shared with ColorFilter).
class NightLightService {
public:
    // Install the tint-apply hook (wired to the colour pipeline in main) and push
    // the current matrix immediately. nullptr detaches.
    static void init(std::function<void(const std::array<double, 9>&)> apply) noexcept;

    // As it is, and changing it: kept, shown on the screen and told to everyone.
    // (com.freebsdx.NightShift is the same light by another name: night_shift_service.cc.)
    [[nodiscard]] static shared::NightLightState state() noexcept;
    static void set(const shared::NightLightState& st) noexcept;

    // Now and then, from the event loop: switches it at the times of its schedule. Only
    // at those times: switched by hand in between, it stays as the user wants it.
    static void tick() noexcept;

    // Is `now` (minutes since midnight) between two "HH:MM" times, the first included?
    // The end may be past midnight. Unreadable times, or twice the same: never.
    [[nodiscard]] static bool within(const char* from, const char* to, int now) noexcept;

    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;

    // Pure: diagonal RGB tint matrix for a state (identity when disabled; warmer =
    // lower green/blue). 6500K ≈ neutral, 2700K ≈ warmest. Test seam.
    [[nodiscard]] static std::array<double, 9> computeMatrix(
        const shared::NightLightState& st) noexcept;
};

}  // namespace fbx::xserver
