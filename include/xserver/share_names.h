#pragma once

// A shared folder of another computer (SMB): what may name one, and its address for
// libsmbclient. Asked by the desktop before xsmb is started, and by xsmb again.

#include <algorithm>
#include <string>
#include <string_view>

namespace fbx::xserver::shares {

inline bool plain(std::string_view s) {                          // no control characters
    return std::none_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
}
// A name or an address (IPv4): never what could be read as an option, a path or a port.
inline bool goodComputer(std::string_view s) {
    if (s.empty() || s.size() > 253 || s.front() == '-' || s.front() == '.' || s.find("..") != s.npos) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
    });
}
// 192.168.0.12, and nothing else.
inline bool goodAddress(std::string_view s) {
    int parts = 0;
    while (true) {
        const size_t dot = s.find('.');
        const std::string_view one = s.substr(0, dot);
        if (one.empty() || one.size() > 3 || one.find_first_not_of("0123456789") != one.npos || (one.size() > 1 && one[0] == '0')) return false;
        int n = 0;
        for (const char c : one) n = n * 10 + (c - '0');
        if (n > 255 || ++parts > 4) return false;
        if (dot == s.npos) return parts == 4;
        s.remove_prefix(dot + 1);
    }
}
// The shared folder's own name, not a path in it. (80 letters is the most Windows gives one.)
inline bool goodFolder(std::string_view s) {
    return !s.empty() && s.size() <= 240 && s != "." && s != ".." && plain(s) && s.find_first_of("/\\:*?\"<>|") == s.npos;
}
// A name to make in it. What can't be in one there isn't only refused: "a:b" is a hidden part of
// the file "a", and "a\b" is b in the folder a.
inline bool goodNewName(std::string_view s) {
    return !s.empty() && s != "." && s != ".." && plain(s) && s.find_first_of("/\\:*?\"<>|") == s.npos;
}
// "name", "DOMAIN\name", or "" for a guest.
inline bool goodUser(std::string_view s) {
    return s.size() <= 200 && plain(s) && s.find('/') == s.npos && std::count(s.begin(), s.end(), '\\') <= 1 && (s.empty() || (s.front() != '\\' && s.back() != '\\'));
}
inline bool goodPassword(std::string_view s) { return s.size() <= 1000 && s.find('\0') == s.npos; }

// One part of an address: all but letters, digits and -_. as %XX, so that nothing in a name
// (a "/", a "%", a "?") means anything there.
inline std::string escaped(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') out += ch;
        else { out += '%'; out += kHex[c >> 4]; out += kHex[c & 15]; }
    }
    return out;
}
// `path` in the folder: "" its top, else names with "/" between.
inline std::string address(std::string_view computer, std::string_view folder, std::string_view path) {
    std::string out = "smb://" + std::string(computer) + "/" + escaped(folder);
    while (!path.empty()) {
        const size_t end = path.find('/');
        out += '/';
        out += escaped(path.substr(0, end));
        if (end == path.npos) break;
        path.remove_prefix(end + 1);
    }
    return out;
}

}  // namespace fbx::xserver::shares
