#pragma once

// A keyboard's or mouse's report descriptor out of its service record: the value of the HID
// profile's HIDDescriptorList (0x0206), as SDP carries it (Core spec, vol 3 part B, 3): a list
// of pairs, the kind (0x22: a report descriptor) and its bytes. Pure; it came over the air.

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace fbx::xserver::hid {

inline constexpr uint16_t kReconnectInitiate = 0x0205, kDescriptorList = 0x0206;
inline constexpr uint8_t  kReportDescriptor = 0x22;

struct Element { uint8_t type = 0; std::span<const uint8_t> body; };

// The next data element, taken off the front of `in`.
[[nodiscard]] inline std::optional<Element> element(std::span<const uint8_t>& in) {
    if (in.empty()) return std::nullopt;
    const uint8_t type = in[0] >> 3, size = in[0] & 7;
    size_t head = 1, len = 0;
    if (size < 5) {
        len = type == 0 ? 0 : size_t{1} << size;
    } else {
        const size_t n = size_t{1} << (size - 5);
        if (in.size() < 1 + n) return std::nullopt;
        for (size_t i = 0; i < n; ++i) len = len << 8 | in[1 + i];
        head += n;
    }
    if (len > in.size() - head) return std::nullopt;
    const Element e{type, in.subspan(head, len)};
    in = in.subspan(head + len);
    return e;
}

[[nodiscard]] inline std::vector<uint8_t> reportDescriptor(std::span<const uint8_t> value) {
    constexpr uint8_t kNumber = 1, kText = 4, kList = 6;
    const auto all = element(value);
    if (!all || all->type != kList) return {};
    auto pairs = all->body;
    while (const auto pair = element(pairs)) {
        if (pair->type != kList) continue;
        auto in = pair->body;
        const auto kind = element(in), bytes = element(in);
        if (kind && bytes && kind->type == kNumber && kind->body.size() == 1 && kind->body[0] == kReportDescriptor && bytes->type == kText)
            return {bytes->body.begin(), bytes->body.end()};
    }
    return {};
}

// Does it connect by itself when it's used again (HIDReconnectInitiate)? One that says no waits to
// be called. (One that doesn't say isn't called: that takes the radio's time, for ever.)
[[nodiscard]] inline bool connectsItself(std::span<const uint8_t> value) {
    constexpr uint8_t kBool = 5;
    const auto v = element(value);
    return !v || v->type != kBool || v->body.size() != 1 || v->body[0] != 0;
}

}  // namespace fbx::xserver::hid
