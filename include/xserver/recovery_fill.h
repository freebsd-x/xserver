#pragma once

// "Remove everything", the last part: what `zpool initialize` passes by.
//
// ZFS (2.4, vdev_initialize.c) keeps how far it got with the 4 MB in front of a disk's data
// counted in, and compares that with places counted without them. So the free space in the first
// 4 MB of each piece of the disk (a metaslab: 512 MB and more) but the first can be left as it
// was; a second run leaves the same. Found on 2026-12-27: all that was left was there.
//
// Here that is written over by Recovery itself, on the closed pool's partition. A wrong place
// would be a file of the new system, so where to write is worked out only from what ZFS's own
// checker says of the closed pool, and only if all of it agrees to the byte:
//   the label    of the very partition written to: this pool, closed, all of it on this one disk
//   the check    every block that's used was found, and they are what the maps say is used
//   the map      of each piece, all there and in order; with
//   the log      of the last changes, which zdb leaves out of its map (it reads them only for a pool
//                it writes to), it adds up to that same number of bytes
// Anything else: no places at all, and nothing is written.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::recovery {

struct Place { uint64_t at = 0, size = 0; bool operator==(const Place&) const = default; };

inline constexpr uint64_t kFront = 4ull << 20;            // two labels and the boot block: VDEV_LABEL_START_SIZE
inline constexpr uint64_t kHead = 2 * kFront;             // of each piece: twice what can be left
inline constexpr uint64_t kSector = 4096;

namespace detail {
inline std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
template <class F> void eachLine(std::string_view text, F f) {
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        f(trimmed(text.substr(0, nl)));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    }
}
// The number at the front of `s`, taken off it with the spaces around it.
inline std::optional<uint64_t> number(std::string_view& s, int base = 10) {
    s = trimmed(s);
    uint64_t n = 0;
    const auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n, base);
    if (err != std::errc{}) return std::nullopt;
    s.remove_prefix(static_cast<size_t>(end - s.data()));
    if (!s.empty() && s.front() != ' ' && s.front() != '\t') return std::nullopt;
    s = trimmed(s);
    return n;
}
// `key`'s number, if exactly one line says it.
inline std::optional<uint64_t> only(std::string_view text, std::string_view key) {
    std::optional<uint64_t> out;
    int seen = 0;
    eachLine(text, [&](std::string_view l) {
        if (!l.starts_with(key)) return;
        ++seen;
        l.remove_prefix(key.size());
        out = number(l);
    });
    return seen == 1 ? out : std::nullopt;
}
inline int lines(std::string_view text, std::string_view line) {
    int n = 0;
    eachLine(text, [&](std::string_view l) { n += l == line; });
    return n;
}
}  // namespace detail

// What's used, by where it starts; each change must fit what was there before it.
class Used {
public:
    bool add(uint64_t at, uint64_t size) {               // (none of it used yet)
        if (size == 0 || at + size < at) return false;
        auto next = all_.lower_bound(at);
        if (next != all_.end() && next->first < at + size) return false;
        if (next != all_.begin() && std::prev(next)->second > at) return false;
        all_[at] = at + size;
        sum_ += size;
        return true;
    }
    bool remove(uint64_t at, uint64_t size) {            // (all of it used, in one place or in several side by side)
        if (size == 0 || at + size < at) return false;
        const uint64_t end = at + size;
        auto i = all_.upper_bound(at);
        if (i == all_.begin()) return false;
        --i;
        for (uint64_t k = at; k < end;) {
            if (i == all_.end() || i->first > k || i->second <= k) return false;
            const uint64_t a = i->first, b = i->second;
            i = all_.erase(i);
            if (a < k) all_[a] = k;
            if (b > end) all_[end] = b;
            k = std::min(b, end);
        }
        sum_ -= size;
        return true;
    }
    [[nodiscard]] uint64_t sum() const { return sum_; }
    [[nodiscard]] const std::map<uint64_t, uint64_t>& all() const { return all_; }

private:
    std::map<uint64_t, uint64_t> all_;
    uint64_t sum_ = 0;
};

// `label`: zdb -l PARTITION. `check`: zdb -e -p … -b POOL. `map`: zdb -e -p … -m --allocated-map POOL.
// `log`: zdb -e -p … -mmmm POOL 0 0 (the first piece only, and the whole log after it).
// `size`: the partition's. The places are the partition's own, from its start. Empty: something didn't agree.
inline std::vector<Place> passedBy(std::string_view label, std::string_view check, std::string_view map, std::string_view log, uint64_t size, const std::string& pool,
                                   std::string* why = nullptr) {
    using namespace detail;
    const auto no = [&](std::string s) { if (why) *why = std::move(s); return std::vector<Place>{}; };
    // The partition.
    const auto shift = only(label, "metaslab_shift:"), asize = only(label, "asize:"), ashift = only(label, "ashift:");
    if (lines(label, "name: '" + pool + "'") != 1 || lines(label, "labels = 0 1 2 3") != 1 || lines(label, "type: 'disk'") != 1 ||
        only(label, "state:") != 1u || only(label, "vdev_children:") != 1u || only(label, "id:") != 0u) return no("the label");
    if (!shift || !asize || !ashift || *shift < 24 || *shift > 40 || *ashift < 9 || *ashift > 12) return no("the label's sizes");
    const uint64_t piece = 1ull << *shift, count = *asize >> *shift;
    if (count == 0 || count > 100'000 || size < kFront || *asize > size - kFront) return no("the partition is smaller than the pool");

    // What's used, by the blocks that were found.
    const auto found = only(check, "bp allocated:"), twice = only(check, "bp deduped:"), cloned = only(check, "bp cloned:");
    if (lines(check, "No leaks (block sum matches space maps exactly)") != 1 || !found || !twice || !cloned) return no("the block check found something");
    if (check.find("leaked space") != std::string_view::npos || check.find("Error counts") != std::string_view::npos) return no("the block check's sums");
    if (*found == 0 || *twice > *found || *cloned > *found - *twice) return no("the block check's numbers");
    const uint64_t used = *found - *twice - *cloned;

    // What's used, by the map: "ALLOC: from size" after its piece's line, and after those when the
    // piece last had its changes put into the map: "unflushed txg=".
    Used all;
    std::vector<uint64_t> since;                          // (by piece)
    int disks = 0;
    bool good = true, counted = false;
    std::string at;                                       // the first line that didn't fit
    const auto each = [&](std::string_view text, auto f) {
        eachLine(text, [&](std::string_view l) { if (good) { f(l); if (!good) at = l.substr(0, 120); } });
    };
    each(map, [&](std::string_view l) {
        const uint64_t next = since.size();               // the piece to come
        if (l.starts_with("vdev ")) {
            l.remove_prefix(5);
            good = good && ++disks == 1 && number(l) == 0u && l.starts_with("metaslab shift");
            if (good) { l.remove_prefix(14); good = number(l) == *shift; }
        } else if (l.starts_with("metaslabs ")) {
            l.remove_prefix(10);
            good = good && !counted && disks == 1 && number(l) == count;
            counted = true;
        } else if (l.starts_with("metaslab ")) {
            l.remove_prefix(9);
            good = good && counted && number(l) == next && l.starts_with("offset ");
            if (!good) return;
            l.remove_prefix(7);
            good = number(l, 16) == next * piece;
            since.push_back(0);
        } else if (l.starts_with("ALLOC")) {
            if (!l.starts_with("ALLOC: ")) { good = false; return; }
            l.remove_prefix(7);
            const auto a = number(l);
            auto n = number(l);
            // (What's used up to the end of a piece is said wrong by zdb 2.4, dump_metaslab(): as if the
            // piece began at 0. Past the first piece that's 0 or below it, which no size can be.)
            if (a && n && *a >= piece && *a < next * piece && *n == piece - *a) n = next * piece - *a;
            good = good && next > 0 && a && n && l.empty() && *n > 0 && *a % kSector == 0 && *n % kSector == 0 && *a >= (next - 1) * piece && *a < next * piece &&
                   *n <= next * piece - *a && all.add(*a, *n);
        } else if (l.starts_with("unflushed txg=")) {
            l.remove_prefix(14);
            const auto t = number(l);
            good = good && next > 0 && since.back() == 0 && t;
            if (good) since.back() = *t;
        }
    });
    if (!good || since.size() != count) return no("the map: " + (at.empty() ? std::to_string(since.size()) + " pieces of " + std::to_string(count) : at));

    // The log: "Log Spacemap object 9 txg 671", and its changes in their order: "[ 1] A range: from-last
    // size: bytes vdev: 0", numbers in hex but the vdev's. One from before the piece's txg is in the map.
    const size_t begins = log.find("Log Space Maps in Pool:");
    if (log.find("INCONSISTENT") != std::string_view::npos) return no("a log of changes that is inconsistent");
    std::optional<uint64_t> txg;
    each(begins == std::string_view::npos ? std::string_view{} : log.substr(begins), [&](std::string_view l) {
        if (l.starts_with("Log Spacemap object ")) {
            l.remove_prefix(20);
            const auto object = number(l);
            if (!object || !l.starts_with("txg ")) { good = false; return; }
            l.remove_prefix(4);
            const auto t = number(l);
            good = good && t && (!txg || *t > *txg);
            txg = t;
            return;
        }
        const size_t what = l.find("] ");
        if (!l.starts_with('[') || what == std::string_view::npos) return;
        l.remove_prefix(what + 2);
        if (l == "PADDING" || l.starts_with("ALLOC: txg ") || l.starts_with("FREE: txg ")) return;
        const bool a = l.starts_with("A range: ");
        if (!txg || (!a && !l.starts_with("F range: "))) { good = false; return; }
        l.remove_prefix(9);
        const size_t dash = l.find('-');
        if (dash == std::string_view::npos) { good = false; return; }
        std::string_view f = l.substr(0, dash);
        l.remove_prefix(dash + 1);
        const auto from = number(f, 16), last = number(l, 16);
        if (!from || !f.empty() || !last || !l.starts_with("size: ")) { good = false; return; }
        l.remove_prefix(6);
        const auto n = number(l, 16);
        if (l.starts_with("vdev: ")) { l.remove_prefix(6); if (number(l) != 0u) good = false; }
        if (!n || !l.empty() || *n == 0 || *last != *from + *n - 1 || *from % kSector != 0 || *n % kSector != 0 || (*from >> *shift) >= count || (*last >> *shift) != (*from >> *shift)) {
            good = false;
            return;
        }
        if (!good || *txg < since[*from >> *shift]) return;
        good = a ? all.add(*from, *n) : all.remove(*from, *n);
    });
    if (!good) return no("the log of changes: " + at);
    if (all.sum() != used) return no("the sums: " + std::to_string(all.sum()) + " bytes used by the map, " + std::to_string(used) + " by the blocks");

    // What's free at the front of each piece.
    std::vector<Place> out;
    for (uint64_t k = 0; k < count; ++k) {
        uint64_t from = k * piece;
        const uint64_t end = from + kHead;
        auto i = all.all().lower_bound(from);
        for (; i != all.all().end() && i->first < end; ++i) {
            if (i->first > from) out.push_back({kFront + from, i->first - from});
            from = i->second;
        }
        if (from < end) out.push_back({kFront + from, end - from});
    }
    for (const auto& p : out)
        if (p.at < kFront || p.size > kHead || p.at + p.size > kFront + *asize) return no("a place outside the pool");
    return out;
}

// Nothing, written there. ZFS has a disk it uses open so that nobody else can write to it: this
// fails while the pool is open.
inline bool fill(const std::string& path, const std::vector<Place>& places, const std::function<void(int)>& percent) {
    if (places.empty()) return false;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const std::vector<char> none(1 << 20, 0);
    uint64_t all = 0, done = 0;
    for (const auto& p : places) all += p.size;
    bool good = true;
    for (const auto& p : places)
        for (uint64_t k = 0; good && k < p.size;) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(none.size(), p.size - k));
            good = ::pwrite(fd, none.data(), n, static_cast<off_t>(p.at + k)) == static_cast<ssize_t>(n);
            k += n;
            const int before = static_cast<int>(100 * done / all);
            done += n;
            if (const int now = static_cast<int>(100 * done / all); now != before && percent) percent(now);
        }
    good = ::fsync(fd) == 0 && good;
    return ::close(fd) == 0 && good;
}

}  // namespace fbx::xserver::recovery
