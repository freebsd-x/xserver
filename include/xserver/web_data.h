#pragma once
// The Browser's bookmarks and history, as kept by WebDataService: what's in them, how
// they're written, and what's suggested for what's typed. No files or sockets here, so
// it's tested on its own (tests/unit/web_data_test.cc).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::webdata {

struct Entry {
    std::string url, title;
    uint64_t    last = 0;     // history: the last visit (unix seconds); a bookmark: when made
    uint32_t    visits = 0;   // history only
};

inline constexpr size_t kMostUrl = 4096, kMostTitle = 300;
inline constexpr size_t kMostHistory = 5000;   // the oldest go
inline constexpr size_t kMostBookmarks = 2000;

// A field as it's kept: no tabs or line ends (they separate the fields), not too long, and
// not cut inside a UTF-8 character.
inline std::string clean(std::string_view in, size_t most) {
    std::string out;
    out.reserve(std::min(in.size(), most));
    for (char c : in) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) continue;
        out += c;
    }
    if (out.size() > most) {
        size_t keep = most;
        while (keep > 0 && (static_cast<unsigned char>(out[keep]) & 0xC0) == 0x80) --keep;
        out.resize(keep);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Only pages that are somewhere: http and https (not data:, about:, the New tab page).
inline bool keepable(std::string_view url) {
    return (url.starts_with("http://") || url.starts_with("https://")) && url.size() <= kMostUrl;
}

// "<url>\t<title>\t<last>\t<visits>\n" each.
inline std::string write(const std::vector<Entry>& all) {
    std::string out;
    for (const Entry& e : all)
        out += e.url + "\t" + e.title + "\t" + std::to_string(e.last) + "\t" + std::to_string(e.visits) + "\n";
    return out;
}

inline std::vector<Entry> read(std::string_view text) {
    std::vector<Entry> out;
    while (!text.empty()) {
        const size_t eol = text.find('\n');
        const std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
        std::vector<std::string_view> f;
        for (size_t at = 0;;) {
            const size_t tab = line.find('\t', at);
            f.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
            if (tab == std::string_view::npos) break;
            at = tab + 1;
        }
        if (f.empty() || !keepable(f[0])) continue;
        Entry e;
        e.url = std::string(f[0]);
        if (f.size() > 1) e.title = clean(f[1], kMostTitle);
        if (f.size() > 2) e.last = std::strtoull(std::string(f[2]).c_str(), nullptr, 10);
        if (f.size() > 3) e.visits = static_cast<uint32_t>(std::strtoul(std::string(f[3]).c_str(), nullptr, 10));
        out.push_back(std::move(e));
    }
    return out;
}

// A page shown: to the front of history (newest first), counted; the oldest go past the most.
inline void visit(std::vector<Entry>& history, std::string_view url, std::string_view title, uint64_t now) {
    if (!keepable(url)) return;
    Entry e;
    const auto it = std::find_if(history.begin(), history.end(), [&](const Entry& h) { return h.url == url; });
    if (it != history.end()) {
        e = std::move(*it);
        history.erase(it);
    } else {
        e.url = std::string(url);
    }
    if (const std::string t = clean(title, kMostTitle); !t.empty()) e.title = t;
    e.last = now;
    ++e.visits;
    history.insert(history.begin(), std::move(e));
    if (history.size() > kMostHistory) history.resize(kMostHistory);
}

inline std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The address as typed: no scheme, no "www.".
inline std::string_view bare(std::string_view url) {
    if (const size_t at = url.find("://"); at != std::string_view::npos) url = url.substr(at + 3);
    if (url.starts_with("www.")) url = url.substr(4);
    return url;
}

// Every word in the address or the title, whatever its case.
inline bool matches(const Entry& e, std::string_view query) {
    const std::string url = lower(e.url), title = lower(e.title), q = lower(query);
    for (size_t at = 0; at < q.size();) {
        const size_t space = q.find(' ', at);
        const std::string word = q.substr(at, space == std::string::npos ? std::string::npos : space - at);
        at = space == std::string::npos ? q.size() : space + 1;
        if (!word.empty() && url.find(word) == std::string::npos && title.find(word) == std::string::npos) return false;
    }
    return true;
}

struct Suggestion {
    bool        bookmark = false;
    std::string url, title;
};

// For what's typed in the address field, best first: an address that begins with it
// above one that only has it somewhere, bookmarks above history, then more visits and the
// more recent. A page in both is there once (as a bookmark).
inline std::vector<Suggestion> suggest(const std::vector<Entry>& bookmarks, const std::vector<Entry>& history,
                                       std::string_view typed, size_t most, uint64_t now) {
    const std::string q = lower(typed);
    if (q.find_first_not_of(' ') == std::string::npos || most == 0) return {};
    struct Scored { double score; Suggestion s; };
    std::vector<Scored> all;
    const auto score = [&](const Entry& e, bool bookmark) {
        const std::string b = lower(bare(e.url));
        double s = b.starts_with(bare(q)) ? 1000 : 0;
        if (bookmark) s += 300;
        s += std::min<double>(e.visits, 50) * 4;
        const double days = e.last && now > e.last ? static_cast<double>(now - e.last) / 86400.0 : 0;
        s += std::max(0.0, 100 - days * 3);   // (a visit this week counts more than one last year)
        return s;
    };
    for (const Entry& e : bookmarks)
        if (matches(e, q)) all.push_back({score(e, true), {true, e.url, e.title}});
    for (const Entry& e : history) {
        if (!matches(e, q)) continue;
        const auto dup = std::find_if(all.begin(), all.end(), [&](const Scored& s) { return s.s.url == e.url; });
        if (dup != all.end()) {
            dup->score += std::min<double>(e.visits, 50) * 4;   // (a bookmark often gone to)
            continue;
        }
        all.push_back({score(e, false), {false, e.url, e.title}});
    }
    std::stable_sort(all.begin(), all.end(), [](const Scored& a, const Scored& b) { return a.score > b.score; });
    std::vector<Suggestion> out;
    for (size_t i = 0; i < all.size() && out.size() < most; ++i) out.push_back(std::move(all[i].s));
    return out;
}

}  // namespace fbx::xserver::webdata
