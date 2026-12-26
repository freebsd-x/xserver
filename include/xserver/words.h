#pragma once
// Something to tell the user: the desktop's words (their own English is the key), with what
// goes in for {0} and {1}. Made anywhere; put in the desktop's language with said(), which is
// for the event loop alone, where the language can change.
#include "xkit/translator.h"

#include <string>
#include <utility>

namespace fbx::xserver {

struct Words {
    // Before a value that's the desktop's words too ("install updates"), not a name or a title.
    static constexpr const char* kSay = "\x01";
    std::string text, a, b;
    bool fills = false;                 // there are values, even if they're empty
    Words(const char* words) : text(words) {}
    Words(std::string words) : text(std::move(words)) {}
    Words(std::string words, std::string first, std::string second = {})
        : text(std::move(words)), a(std::move(first)), b(std::move(second)), fills(true) {}
    [[nodiscard]] std::string said() const { return fills ? xkit::trf(text, {value(a), value(b)}) : xkit::tr(text); }

private:
    static std::string value(const std::string& v) { return v.starts_with(kSay) ? xkit::tr(v.substr(1)) : v; }
};

}  // namespace fbx::xserver
