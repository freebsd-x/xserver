// What the remote desktop sends of the screen (xserver/rfb_encode.h).
//
// MIT License, (c) 2026 The FreeBSD-X Project.
#include "xserver/rfb_encode.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <zlib.h>

namespace fbx::xserver::rfb {

namespace {

constexpr uint32_t kTile = 64;

[[nodiscard]] uint32_t xrgbAt(const uint8_t* picture, uint32_t stride, uint32_t x, uint32_t y) noexcept {
    uint32_t p;
    std::memcpy(&p, picture + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4, 4);
    return p & 0x00ffffffu;
}

// A colour's eight bits as one of 0..max.
[[nodiscard]] uint32_t scaled(uint32_t eight, uint16_t max) noexcept {
    return max == 255 ? eight : (eight * max + 127) / 255;
}

}  // namespace

std::optional<PixelFormat> PixelFormat::parse(const uint8_t raw[16]) noexcept {
    PixelFormat f;
    f.bpp = raw[0];
    f.depth = raw[1];
    f.big_endian = raw[2] != 0;
    if (raw[3] == 0) return std::nullopt;                           // a colour map
    if (f.bpp != 8 && f.bpp != 16 && f.bpp != 32) return std::nullopt;
    f.rmax = static_cast<uint16_t>(raw[4] << 8 | raw[5]);
    f.gmax = static_cast<uint16_t>(raw[6] << 8 | raw[7]);
    f.bmax = static_cast<uint16_t>(raw[8] << 8 | raw[9]);
    f.rshift = raw[10];
    f.gshift = raw[11];
    f.bshift = raw[12];
    // (Each colour within the pixel: a shift past it would be undefined here.)
    const auto fits = [&](uint16_t max, uint8_t shift) { return max != 0 && shift < f.bpp && (static_cast<uint64_t>(max) << shift) < (uint64_t{1} << f.bpp); };
    if (!fits(f.rmax, f.rshift) || !fits(f.gmax, f.gshift) || !fits(f.bmax, f.bshift)) return std::nullopt;
    return f;
}

void PixelFormat::write(uint8_t raw[16]) const noexcept {
    const uint8_t all[16] = {bpp, depth, static_cast<uint8_t>(big_endian), 1,
                             static_cast<uint8_t>(rmax >> 8), static_cast<uint8_t>(rmax), static_cast<uint8_t>(gmax >> 8), static_cast<uint8_t>(gmax),
                             static_cast<uint8_t>(bmax >> 8), static_cast<uint8_t>(bmax), rshift, gshift, bshift, 0, 0, 0};
    std::memcpy(raw, all, sizeof(all));
}

bool PixelFormat::ours() const noexcept {
    return bpp == 32 && !big_endian && rmax == 255 && gmax == 255 && bmax == 255 && rshift == 16 && gshift == 8 && bshift == 0;
}

uint32_t PixelFormat::value(uint32_t xrgb) const noexcept {
    return scaled((xrgb >> 16) & 0xff, rmax) << rshift | scaled((xrgb >> 8) & 0xff, gmax) << gshift | scaled(xrgb & 0xff, bmax) << bshift;
}

unsigned PixelFormat::cpixelBytes() const noexcept {
    if (bpp != 32 || depth > 24) return bytes();
    const uint32_t most = static_cast<uint32_t>(rmax) << rshift | static_cast<uint32_t>(gmax) << gshift | static_cast<uint32_t>(bmax) << bshift;
    return most < (1u << 24) || (most & 0xffu) == 0 ? 3 : 4;
}

void PixelFormat::put(uint32_t xrgb, std::vector<uint8_t>& out, bool cpixel) const {
    const uint32_t v = value(xrgb);
    if (bpp == 8) {
        out.push_back(static_cast<uint8_t>(v));
        return;
    }
    if (bpp == 16) {
        const uint8_t hi = static_cast<uint8_t>(v >> 8), lo = static_cast<uint8_t>(v);
        out.push_back(big_endian ? hi : lo);
        out.push_back(big_endian ? lo : hi);
        return;
    }
    // Thirty-two bits: all four bytes in the viewer's order, or as a CPIXEL the three the
    // colours are in (the low three if they fit there, else the high three).
    std::array<uint8_t, 4> b = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16), static_cast<uint8_t>(v >> 24)};
    size_t from = 0, count = 4;
    if (cpixel && cpixelBytes() == 3) {
        const uint32_t most = static_cast<uint32_t>(rmax) << rshift | static_cast<uint32_t>(gmax) << gshift | static_cast<uint32_t>(bmax) << bshift;
        from = most < (1u << 24) ? 0 : 1;   // (b is low byte first)
        count = 3;
    }
    if (big_endian)
        for (size_t i = from + count; i-- > from;) out.push_back(b[i]);
    else
        for (size_t i = from; i < from + count; ++i) out.push_back(b[i]);
}

std::vector<Rect> changed(const uint8_t* now, const uint8_t* before, uint32_t width, uint32_t height, uint32_t stride) {
    std::vector<Rect> all;
    size_t row_from = 0;   // where the row of tiles above began in `all`
    size_t row_count = 0;
    for (uint32_t ty = 0; ty < height; ty += kTile) {
        const uint32_t th = std::min(kTile, height - ty);
        std::vector<Rect> row;
        for (uint32_t tx = 0; tx < width; tx += kTile) {
            const uint32_t tw = std::min(kTile, width - tx);
            bool differs = false;
            for (uint32_t y = ty; y < ty + th && !differs; ++y) {
                const size_t at = static_cast<size_t>(y) * stride + static_cast<size_t>(tx) * 4;
                differs = std::memcmp(now + at, before + at, static_cast<size_t>(tw) * 4) != 0;
            }
            if (!differs) continue;
            if (!row.empty() && row.back().x + row.back().w == tx) row.back().w = static_cast<uint16_t>(row.back().w + tw);
            else row.push_back({static_cast<uint16_t>(tx), static_cast<uint16_t>(ty), static_cast<uint16_t>(tw), static_cast<uint16_t>(th)});
        }
        // The same stretches as the row above, right under it: those grow instead.
        bool same = row.size() == row_count && !row.empty();
        for (size_t i = 0; same && i < row.size(); ++i) {
            const Rect& above = all[row_from + i];
            same = above.x == row[i].x && above.w == row[i].w && above.y + above.h == row[i].y;
        }
        if (same) {
            for (size_t i = 0; i < row.size(); ++i) all[row_from + i].h = static_cast<uint16_t>(all[row_from + i].h + row[i].h);
        } else {
            row_from = all.size();
            row_count = row.size();
            all.insert(all.end(), row.begin(), row.end());
        }
    }
    return all;
}

void raw(const PixelFormat& format, const uint8_t* picture, uint32_t stride, Rect r, std::vector<uint8_t>& out) {
    out.reserve(out.size() + static_cast<size_t>(r.w) * r.h * format.bytes());
    for (uint32_t y = r.y; y < static_cast<uint32_t>(r.y) + r.h; ++y) {
        const uint8_t* line = picture + static_cast<size_t>(y) * stride + static_cast<size_t>(r.x) * 4;
        if (format.ours()) {
            out.insert(out.end(), line, line + static_cast<size_t>(r.w) * 4);
            continue;
        }
        for (uint32_t x = 0; x < r.w; ++x) format.put(xrgbAt(line, 0, x, 0), out);
    }
}

void cursor(const PixelFormat& format, const uint32_t* argb, uint32_t stride, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            // (Its colours are dimmed by its alpha at the edges: as they'd be without, for
            // a viewer that shows a pixel wholly or not at all.)
            const uint32_t p = argb[static_cast<size_t>(y) * stride + x], alpha = p >> 24;
            const auto full = [alpha](uint32_t c) { return alpha == 0 ? 0u : std::min(255u, c * 255 / alpha); };
            format.put(full((p >> 16) & 0xff) << 16 | full((p >> 8) & 0xff) << 8 | full(p & 0xff), out);
        }
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t byte = 0;
        for (uint32_t x = 0; x < w; ++x) {
            if (argb[static_cast<size_t>(y) * stride + x] >> 24 >= 128) byte = static_cast<uint8_t>(byte | 0x80u >> (x % 8));
            if (x % 8 == 7 || x == w - 1) {
                out.push_back(byte);
                byte = 0;
            }
        }
    }
}

std::string fromLatin1(std::string_view cut) {
    std::string out;
    out.reserve(cut.size());
    for (size_t i = 0; i < cut.size(); ++i) {
        const auto c = static_cast<uint8_t>(cut[i]);
        if (c == 0) break;
        if (c == '\r') {                               // (a viewer on Windows: CR LF, or a CR alone)
            out.push_back('\n');
            if (i + 1 < cut.size() && cut[i + 1] == '\n') ++i;
        } else if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back(static_cast<char>(0xc0 | c >> 6));
            out.push_back(static_cast<char>(0x80 | (c & 0x3f)));
        }
    }
    return out;
}

std::string toLatin1(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
        const auto c = static_cast<uint8_t>(utf8[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        // A character of two bytes up to U+00FF is 8859-1's; any other isn't. Its
        // following bytes go with it either way.
        const bool ours = (c == 0xc2 || c == 0xc3) && i + 1 < utf8.size() && (static_cast<uint8_t>(utf8[i + 1]) & 0xc0) == 0x80;
        out.push_back(ours ? static_cast<char>((c & 0x03) << 6 | (static_cast<uint8_t>(utf8[i + 1]) & 0x3f)) : '?');
        ++i;
        while (i < utf8.size() && (static_cast<uint8_t>(utf8[i]) & 0xc0) == 0x80) ++i;
    }
    return out;
}

std::vector<uint8_t> packText(std::string_view utf8) {
    std::string plain;
    plain.reserve(utf8.size() + utf8.size() / 16 + 8);
    plain.append(4, '\0');
    for (const char c : utf8) {
        if (c == '\n') plain.push_back('\r');
        plain.push_back(c);
    }
    plain.push_back('\0');
    const auto length = static_cast<uint32_t>(plain.size() - 4);   // (the NUL counted)
    plain[0] = static_cast<char>(length >> 24);
    plain[1] = static_cast<char>(length >> 16);
    plain[2] = static_cast<char>(length >> 8);
    plain[3] = static_cast<char>(length);
    uLongf packed = compressBound(static_cast<uLong>(plain.size()));
    std::vector<uint8_t> out(packed);
    if (compress2(out.data(), &packed, reinterpret_cast<const Bytef*>(plain.data()), static_cast<uLong>(plain.size()), Z_DEFAULT_COMPRESSION) != Z_OK) return {};
    out.resize(packed);
    return out;
}

std::optional<std::string> unpackText(uint32_t flags, const uint8_t* packed, size_t size) {
    if ((flags & kClipText) == 0) return std::nullopt;
    // Its four bytes of length and the text, which is the first format in it; what's
    // after that (other formats) isn't unpacked at all.
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return std::nullopt;
    z.next_in = const_cast<Bytef*>(packed);
    z.avail_in = static_cast<uInt>(size);
    std::string plain;
    size_t want = 4;                                   // (then 4 + its length)
    bool sized = false;
    std::optional<std::string> text;
    for (;;) {
        const size_t had = plain.size();
        plain.resize(want);
        z.next_out = reinterpret_cast<Bytef*>(plain.data() + had);
        z.avail_out = static_cast<uInt>(want - had);
        const int done = inflate(&z, Z_SYNC_FLUSH);
        if (z.avail_out != 0 || (done != Z_OK && done != Z_STREAM_END)) break;   // damaged, or shorter than it says
        if (!sized) {
            const uint32_t length = static_cast<uint32_t>(static_cast<uint8_t>(plain[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(plain[1])) << 16 |
                                    static_cast<uint32_t>(static_cast<uint8_t>(plain[2])) << 8 | static_cast<uint8_t>(plain[3]);
            if (length > kClipMost) break;
            sized = true;
            want = 4 + static_cast<size_t>(length);
            if (length != 0) continue;
        }
        // CR LF to a line feed, as far as its NUL.
        text.emplace();
        for (size_t i = 4; i < plain.size() && plain[i] != '\0'; ++i) {
            if (plain[i] == '\r' && i + 1 < plain.size() && plain[i + 1] == '\n') continue;
            text->push_back(plain[i]);
        }
        break;
    }
    inflateEnd(&z);
    return text;
}

struct Zrle::Stream {
    z_stream z{};
    bool     ready = false;
};

Zrle::Zrle() : z_(std::make_unique<Stream>()) {
    z_->ready = deflateInit(&z_->z, Z_DEFAULT_COMPRESSION) == Z_OK;
}

Zrle::~Zrle() {
    if (z_->ready) deflateEnd(&z_->z);
}

bool Zrle::encode(const PixelFormat& format, const uint8_t* picture, uint32_t stride, Rect r, std::vector<uint8_t>& out) {
    if (!z_->ready) return false;
    tiles_.clear();
    std::array<uint32_t, 16> palette{};
    for (uint32_t ty = r.y; ty < static_cast<uint32_t>(r.y) + r.h; ty += kTile) {
        const uint32_t th = std::min(kTile, static_cast<uint32_t>(r.y) + r.h - ty);
        for (uint32_t tx = r.x; tx < static_cast<uint32_t>(r.x) + r.w; tx += kTile) {
            const uint32_t tw = std::min(kTile, static_cast<uint32_t>(r.x) + r.w - tx);
            // Its colours, as far as sixteen: one is a solid tile, up to sixteen a palette
            // with each pixel its place in it, more the pixels as they are.
            size_t colours = 0;
            bool many = false;
            for (uint32_t y = ty; y < ty + th && !many; ++y)
                for (uint32_t x = tx; x < tx + tw; ++x) {
                    const uint32_t p = xrgbAt(picture, stride, x, y);
                    if (std::find(palette.begin(), palette.begin() + static_cast<std::ptrdiff_t>(colours), p) != palette.begin() + static_cast<std::ptrdiff_t>(colours)) continue;
                    if (colours == palette.size()) { many = true; break; }
                    palette[colours++] = p;
                }
            if (many) {
                tiles_.push_back(0);                                 // raw
                for (uint32_t y = ty; y < ty + th; ++y)
                    for (uint32_t x = tx; x < tx + tw; ++x) format.put(xrgbAt(picture, stride, x, y), tiles_, true);
                continue;
            }
            if (colours == 1) {
                tiles_.push_back(1);                                 // solid
                format.put(palette[0], tiles_, true);
                continue;
            }
            tiles_.push_back(static_cast<uint8_t>(colours));        // packed palette, of 2 to 16
            for (size_t i = 0; i < colours; ++i) format.put(palette[i], tiles_, true);
            const unsigned bits = colours == 2 ? 1 : colours <= 4 ? 2 : 4;
            for (uint32_t y = ty; y < ty + th; ++y) {
                // (Each row begins a byte: the last of a row is padded.)
                uint8_t byte = 0;
                unsigned used = 0;
                for (uint32_t x = tx; x < tx + tw; ++x) {
                    const uint32_t p = xrgbAt(picture, stride, x, y);
                    const auto index = static_cast<unsigned>(std::find(palette.begin(), palette.begin() + static_cast<std::ptrdiff_t>(colours), p) - palette.begin());
                    byte = static_cast<uint8_t>(byte | index << (8 - bits - used));
                    used += bits;
                    if (used == 8) {
                        tiles_.push_back(byte);
                        byte = 0;
                        used = 0;
                    }
                }
                if (used != 0) tiles_.push_back(byte);
            }
        }
    }

    // Packed, and flushed so the viewer can unpack all of this rectangle now.
    const size_t length_at = out.size();
    out.resize(length_at + 4);
    z_stream& z = z_->z;
    z.next_in = tiles_.data();
    z.avail_in = static_cast<uInt>(tiles_.size());
    for (;;) {
        const size_t had = out.size();
        out.resize(had + 16384);
        z.next_out = out.data() + had;
        z.avail_out = 16384;
        const int done = deflate(&z, Z_SYNC_FLUSH);
        out.resize(had + (16384 - z.avail_out));
        if (done != Z_OK && done != Z_BUF_ERROR) {
            out.resize(length_at);
            z_->ready = false;   // (the stream is no longer what the viewer has: no more ZRLE)
            return false;
        }
        if (z.avail_in == 0 && z.avail_out != 0) break;
    }
    const auto length = static_cast<uint32_t>(out.size() - length_at - 4);
    out[length_at] = static_cast<uint8_t>(length >> 24);
    out[length_at + 1] = static_cast<uint8_t>(length >> 16);
    out[length_at + 2] = static_cast<uint8_t>(length >> 8);
    out[length_at + 3] = static_cast<uint8_t>(length);
    return true;
}

}  // namespace fbx::xserver::rfb
