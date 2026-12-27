#pragma once
// A notice as it goes from the data helper (xdata) to the server, which puts it in the person's
// language: its words and what goes in them, each ended by a zero.
#include "xserver/xbus_reply.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

inline std::string packTold(const svc::Told& t) {
    std::string out;
    for (const std::string& s : {t.app, t.title.text, t.title.a, t.title.b, std::string(t.title.fills ? "1" : ""), t.why.text, t.why.a, t.why.b,
                                 std::string(t.why.fills ? "1" : ""), std::string(t.kept ? "1" : "")}) {
        out += s.substr(0, s.find('\0'));
        out += '\0';
    }
    return out;
}

inline std::optional<svc::Told> unpackTold(std::string_view text) {
    std::vector<std::string> f;
    for (size_t end; (end = text.find('\0')) != std::string_view::npos; text.remove_prefix(end + 1)) f.emplace_back(text.substr(0, end));
    if (f.size() != 10 || !text.empty() || f[1].empty()) return std::nullopt;
    const auto words = [&f](size_t at) { return f[at + 3].empty() ? Words(f[at]) : Words(f[at], f[at + 1], f[at + 2]); };
    svc::Told t{f[0], words(1), words(5)};
    t.kept = !f[9].empty();
    return t;
}

}  // namespace fbx::xserver
