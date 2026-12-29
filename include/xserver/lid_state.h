#pragma once

// Whether the laptop's lid is shut, from the kernel (acpi_lid(4)).
//
// libinput says when it changes, but only while its devices are open. They
// aren't during sleep or on another console, so a lid opened to wake the
// computer goes unseen: libinput reports only a shut lid when it opens the
// device again. Asked for on coming back.

#include <optional>
#include <sys/types.h>
#include <sys/sysctl.h>

namespace fbx::xserver::lid {

// true shut, false open, nullopt: no lid here (a desktop computer).
inline std::optional<bool> closed(const char* name = "dev.acpi_lid.0.state") noexcept {
    int open = 1;
    size_t len = sizeof(open);
    if (::sysctlbyname(name, &open, &len, nullptr, 0) != 0 || len != sizeof(open)) return std::nullopt;
    return open == 0;
}

// What a lid means with a monitor there: the work goes on on the monitor, and only the
// laptop's own screen is dark. Without one, shut is shut.
struct Wanted {
    bool panel;    // the laptop's own screen is used
    bool closed;   // nobody can see a thing: dark, keys go nowhere, asleep if that's chosen
};
[[nodiscard]] constexpr Wanted wanted(bool shut, bool monitor) noexcept {
    return {!(shut && monitor), shut && !monitor};
}

} // namespace fbx::xserver::lid
