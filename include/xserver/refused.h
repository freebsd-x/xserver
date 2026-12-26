#pragma once
// A root action that didn't happen: why, as a notice. For someone who isn't an administrator
// there's one already (setOnNeedsAdministrator), and nothing for one that worked.
#include "xserver/priv_broker.h"
#include "xserver/xbus_reply.h"

#include <optional>

namespace fbx::xserver {

// What to tell of `rc` (runPrivilegedOp's); nothing when there's nothing to.
[[nodiscard]] inline std::optional<Words> whyRefused(int rc, Words otherwise) {
    if (rc == 0 || rc == kNeedsAdministrator) return std::nullopt;
    if (rc == kBrokerUnreachable) return Words(kNoRootHelper);
    if (rc == -EAGAIN) return Words("The system is busy with something else. Try again in a moment.");
    return otherwise;
}

inline void tellRefused(const char* app, Words title, int rc, Words otherwise) {
    if (auto why = whyRefused(rc, std::move(otherwise))) svc::tellUser(app, std::move(title), std::move(*why));
}

}  // namespace fbx::xserver
