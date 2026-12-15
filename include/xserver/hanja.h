#pragma once

// Hangul to Hanja: the dictionary (data/hanja.txt, "읽기:漢字:뜻" lines sorted by
// reading), and the list of choices the user picks from. Any converting input method
// can use the list. Dependency-free / unit-testable.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::hanja {

struct Choice {
    std::string text, note;
    std::size_t replaces = 0;   // bytes before the caret it stands for
};

inline constexpr std::size_t kMaxReading = 18 * 3;   // the dictionary's longest, in bytes
inline constexpr std::size_t kMaxChoices = 512;

// The entries for one reading, in the dictionary's order (the usual one first).
inline std::vector<Choice> lookup(std::string_view dict, std::string_view reading) {
    std::vector<Choice> out;
    if (reading.empty() || reading.find_first_of(":\n#") != std::string_view::npos) return out;
    const auto lineStart = [&](std::size_t at) {
        while (at > 0 && dict[at - 1] != '\n') --at;
        return at;
    };
    const auto lineAt = [&](std::size_t start) { return dict.substr(start, dict.find('\n', start) - start); };
    // Header lines and blank ones sort before everything.
    const auto before = [&](std::string_view line) {
        return line.empty() || line[0] == '#' || line.substr(0, line.find(':')) < reading;
    };
    std::size_t lo = 0, hi = dict.size();   // the first line not before it starts in [lo, hi]
    while (lo < hi) {
        const std::size_t start = lineStart(lo + (hi - lo) / 2);
        const std::string_view line = lineAt(start);
        if (before(line)) lo = std::min(start + line.size() + 1, dict.size());
        else hi = start;
    }
    while (lo < dict.size() && out.size() < kMaxChoices) {
        const std::string_view line = lineAt(lo);
        const std::size_t a = line.find(':');
        if (a == std::string_view::npos || line.substr(0, a) != reading) break;
        const std::size_t b = line.find(':', a + 1);
        const std::string_view text = line.substr(a + 1, b == std::string_view::npos ? b : b - a - 1);
        if (!text.empty()) out.push_back({std::string(text), b == std::string_view::npos ? std::string{} : std::string(line.substr(b + 1)), reading.size()});
        lo += line.size() + 1;
    }
    return out;
}

// What the text before the caret could turn into: the longest word that ends there
// first, then shorter ones.
inline std::vector<Choice> choices(std::string_view dict, std::string_view before) {
    std::vector<Choice> out;
    if (before.size() > kMaxReading) before.remove_prefix(before.size() - kMaxReading);
    for (std::size_t i = 0; i < before.size() && out.size() < kMaxChoices; ++i) {
        if ((static_cast<unsigned char>(before[i]) & 0xC0) == 0x80) continue;   // inside a character
        for (Choice& c : lookup(dict, before.substr(i))) {
            if (out.size() == kMaxChoices) break;
            out.push_back(std::move(c));
        }
    }
    return out;
}

// The open list: nine to a page, picked by number, arrows and Enter, or a click.
class List {
public:
    static constexpr std::size_t kPage = 9;
    enum class Key { Ignored, Moved, Chosen, Closed };

    void open(std::vector<Choice> items) { items_ = std::move(items); at_ = 0; }
    void close() noexcept { items_.clear(); at_ = 0; }
    [[nodiscard]] bool isOpen() const noexcept { return !items_.empty(); }
    [[nodiscard]] const std::vector<Choice>& items() const noexcept { return items_; }
    [[nodiscard]] std::size_t selected() const noexcept { return at_; }
    [[nodiscard]] std::size_t pageStart() const noexcept { return at_ / kPage * kPage; }
    [[nodiscard]] std::size_t pageSize() const noexcept { return std::min(kPage, items_.size() - pageStart()); }
    bool select(std::size_t row) noexcept {   // on this page
        if (!isOpen() || row >= pageSize()) return false;
        at_ = pageStart() + row;
        return true;
    }

    // An evdev key. Ignored: the list doesn't use it.
    Key key(uint32_t code) noexcept {
        if (!isOpen()) return Key::Ignored;
        const std::size_t last = items_.size() - 1;
        if (code >= 2 && code <= 10) return select(code - 2) ? Key::Chosen : Key::Moved;        // 1…9
        if (code >= 79 && code <= 81) return select(code - 79) ? Key::Chosen : Key::Moved;      // keypad 1…3
        if (code >= 75 && code <= 77) return select(code - 75 + 3) ? Key::Chosen : Key::Moved;  // 4…6
        if (code >= 71 && code <= 73) return select(code - 71 + 6) ? Key::Chosen : Key::Moved;  // 7…9
        switch (code) {
        case 103: at_ = at_ == 0 ? last : at_ - 1; return Key::Moved;                       // Up
        case 108: case 57: at_ = at_ == last ? 0 : at_ + 1; return Key::Moved;              // Down, Space
        case 104: case 105: at_ = at_ >= kPage ? at_ - kPage : 0; return Key::Moved;        // Page Up, Left
        case 109: case 106: at_ = std::min(at_ + kPage, last); return Key::Moved;           // Page Down, Right
        case 28: case 96: return Key::Chosen;                                               // Enter
        case 1: close(); return Key::Closed;                                                // Esc
        default: return Key::Ignored;
        }
    }

private:
    std::vector<Choice> items_;
    std::size_t at_{0};
};

}  // namespace fbx::xserver::hanja
