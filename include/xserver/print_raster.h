#pragma once
// Pages as pictures, for a printer that takes no PDF: PWG Raster (PWG 5102.4, IPP Everywhere's)
// and Apple's URF (AirPrint's). Both send each line as runs: a byte that says how often the
// line comes, then a byte per run, "the next pixel n+1 times" (0 to 127) or "257-n pixels as
// they are" (129 to 255). Our own. Pure logic.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace fbx::xserver::raster {

enum class Kind { Pwg, Urf };

struct Page {
    uint32_t width = 0, height = 0;     // pixels
    uint32_t dpi = 300;
    uint32_t channels = 3;              // 3: sRGB, 8 bits each; 1: sGray
    bool     two_sided = false, short_edge = false;
    uint32_t pages = 0;                 // of the document, for PWG's TotalPageCount; 0 unknown
    uint32_t width_pt = 0, height_pt = 0;   // the paper, in points (1/72 inch)
    std::string size_name;              // PWG's name of it: "iso_a4_210x297mm"
};

namespace detail {
inline void be32(char* at, uint32_t v) {
    at[0] = static_cast<char>(v >> 24); at[1] = static_cast<char>(v >> 16);
    at[2] = static_cast<char>(v >> 8);  at[3] = static_cast<char>(v);
}
inline void text(char* at, size_t size, std::string_view s) {
    std::memcpy(at, s.data(), std::min(s.size(), size - 1));
}
}  // namespace detail

// What a file begins with.
inline std::string begin(Kind k, uint32_t pages) {
    if (k == Kind::Pwg) return "RaS2";
    std::string h("UNIRAST", 8);
    h.resize(12);
    detail::be32(h.data() + 8, pages);
    return h;
}

// What a page begins with.
inline std::string header(Kind k, const Page& p) {
    using detail::be32;
    if (k == Kind::Urf) {
        std::string h(32, '\0');
        h[0] = static_cast<char>(p.channels * 8);
        h[1] = static_cast<char>(p.channels == 1 ? 0 : 1);             // sGray, sRGB
        h[2] = static_cast<char>(!p.two_sided ? 1 : p.short_edge ? 3 : 2);
        h[3] = 4;                                                       // normal quality
        be32(h.data() + 12, p.width);
        be32(h.data() + 16, p.height);
        be32(h.data() + 20, p.dpi);
        return h;
    }
    std::string h(1796, '\0');
    char* const b = h.data();
    detail::text(b + 0, 64, "PwgRaster");
    be32(b + 272, p.two_sided);                   // Duplex
    be32(b + 276, p.dpi);                         // HWResolution
    be32(b + 280, p.dpi);
    be32(b + 340, 1);                             // NumCopies: copies are IPP's
    be32(b + 352, p.width_pt);                    // PageSize
    be32(b + 356, p.height_pt);
    be32(b + 368, p.two_sided && p.short_edge);   // Tumble
    be32(b + 372, p.width);
    be32(b + 376, p.height);
    be32(b + 384, 8);                             // bits per colour
    be32(b + 388, p.channels * 8);                // bits per pixel
    be32(b + 392, p.width * p.channels);          // bytes per line
    be32(b + 400, p.channels == 1 ? 18 : 19);     // sGray, sRGB
    be32(b + 420, p.channels);                    // NumColors
    be32(b + 452, p.pages);                       // TotalPageCount
    be32(b + 456, 1);                             // CrossFeedTransform
    be32(b + 460, 1);                             // FeedTransform
    detail::text(b + 1732, 64, p.size_name);
    return h;
}

// One line, `width` pixels of `channels` bytes, shown `repeat` times (1 to 256), as runs.
inline void line(std::string& out, const uint8_t* px, uint32_t width, uint32_t channels, uint32_t repeat) {
    out += static_cast<char>(std::clamp<uint32_t>(repeat, 1, 256) - 1);
    const auto same = [&](uint32_t a, uint32_t b) { return std::memcmp(px + a * channels, px + b * channels, channels) == 0; };
    for (uint32_t x = 0; x < width;) {
        uint32_t n = 1;
        while (x + n < width && n < 128 && same(x, x + n)) ++n;
        if (n > 1) {                                      // a run of one pixel
            out += static_cast<char>(n - 1);
            out.append(reinterpret_cast<const char*>(px + x * channels), channels);
            x += n;
            continue;
        }
        // Pixels as they are, until two in a row are the same (or 128 of them).
        n = 1;
        while (x + n < width && n < 128 && !(x + n + 1 < width && same(x + n, x + n + 1))) ++n;
        out += static_cast<char>(n == 1 ? 0 : 257 - n);          // (one pixel: a run of one)
        out.append(reinterpret_cast<const char*>(px + x * channels), static_cast<size_t>(n) * channels);
        x += n;
    }
}

// A whole page: `pixels` is height lines of width × channels bytes. Lines that are the same
// as the one before go as one, up to 256.
inline std::string page(Kind k, const Page& p, const uint8_t* pixels) {
    std::string out = header(k, p);
    const size_t stride = static_cast<size_t>(p.width) * p.channels;
    for (uint32_t y = 0; y < p.height;) {
        uint32_t n = 1;
        while (y + n < p.height && n < 256 && std::memcmp(pixels + y * stride, pixels + (y + n) * stride, stride) == 0) ++n;
        line(out, pixels + y * stride, p.width, p.channels, n);
        y += n;
    }
    return out;
}

// Reading runs back: the line `line()` wrote, for the tests and to check a page before it goes.
// Returns the bytes read, 0 if they don't make a line of `width` pixels.
inline size_t unline(std::string_view in, uint32_t width, uint32_t channels, std::string& line_out, uint32_t& repeat) {
    if (in.empty()) return 0;
    repeat = static_cast<uint8_t>(in[0]) + 1u;
    line_out.clear();
    size_t at = 1;
    const size_t want = static_cast<size_t>(width) * channels;
    while (line_out.size() < want) {
        if (at >= in.size()) return 0;
        const uint8_t c = static_cast<uint8_t>(in[at++]);
        if (c == 128) return 0;
        if (c < 128) {
            if (at + channels > in.size()) return 0;
            for (uint32_t i = 0; i <= c; ++i) line_out.append(in.substr(at, channels));
            at += channels;
        } else {
            const size_t n = static_cast<size_t>(257 - c) * channels;
            if (at + n > in.size()) return 0;
            line_out.append(in.substr(at, n));
            at += n;
        }
    }
    return line_out.size() == want ? at : 0;
}

// The paper sizes the print window offers (its paper_: 0 Letter, 1 A4, 2 Legal, 3 A3).
struct Paper { const char* name; uint32_t width_pt, height_pt; double width_in, height_in; };
inline constexpr Paper kPapers[] = {
    {"na_letter_8.5x11in", 612, 792, 8.5, 11.0},
    {"iso_a4_210x297mm", 595, 842, 210 / 25.4, 297 / 25.4},
    {"na_legal_8.5x14in", 612, 1008, 8.5, 14.0},
    {"iso_a3_297x420mm", 842, 1191, 297 / 25.4, 420 / 25.4},
};
inline const Paper& paper(uint32_t i) noexcept { return kPapers[i <= 3 ? i : 1]; }

}  // namespace fbx::xserver::raster
