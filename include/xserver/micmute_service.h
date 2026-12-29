#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <functional>
#include <memory>

namespace fbx::xserver {

namespace micmute {
// What to do with the microphone's level (0 to 100): `write` it (-1: leave it alone) and `keep`
// it for turning it on again (0: nothing to keep). One that isn't muted is left as it is: 80 was
// written at each start of the desktop, over whatever it had been set to.
struct Step { int write = -1; int keep = 0; };
constexpr Step next(bool muted, int now, int kept) noexcept {
    if (muted) return {now > 0 ? 0 : -1, now > 0 ? now : 0};
    if (now > 0) return {};
    return {kept > 0 && kept <= 100 ? kept : 80, 0};
}
}  // namespace micmute

// com.freebsdx.MicMute — mic mute. Persisted + broadcast, and actually gated at
// the OSS mixer via the apply hook registered in init().
class MicMuteService {
public:
    // apply(muted) is called on change + once at startup with the persisted
    // value (wired in main.cc to applyToMixer). Left unset in tests so the
    // handler has no hardware side effects.
    static void init(std::function<void(bool)> apply) noexcept;
    // Zero the mic input level at /dev/mixer when muted; restore it when not.
    static void applyToMixer(bool muted) noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;
};

}  // namespace fbx::xserver
