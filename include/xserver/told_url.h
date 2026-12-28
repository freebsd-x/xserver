// What the desktop's log says of an address that was asked for. The log is kept, and may be
// sent with a report: a web page's address says what its reader looked for, and Maps' and
// Weather's where they are. So a page's is left out, and an app's is its server alone; whole
// only when asked for (XWEB_PAGE_LOG=1, as for what pages say in their consoles).
#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

namespace fbx::xserver {

inline bool wholeAddressesTold() {
    static const bool asked = [] {
        const char* e = std::getenv("XWEB_PAGE_LOG");
        return e && *e && std::string_view(e) != "0";
    }();
    return asked;
}

inline std::string toldUrl(std::string_view url, bool web, bool whole = wholeAddressesTold()) {
    if (whole) return std::string(url.substr(0, 200));
    if (web) return "a page's address";
    const size_t scheme = url.find("://");
    if (scheme == std::string_view::npos) return "an address";
    std::string_view host = url.substr(scheme + 3);
    host = host.substr(0, host.find_first_of("/?#\\"));
    if (const size_t at = host.rfind('@'); at != std::string_view::npos) host = host.substr(at + 1);   // (a name and password)
    return std::string(url.substr(0, scheme + 3)) + std::string(host);
}

// A file's name, as downloads have.
inline std::string toldName(const std::string& name) { return wholeAddressesTold() ? ": " + name : std::string{}; }

}  // namespace fbx::xserver
