#pragma once
// What the remote desktop sends of the screen, in the RFB protocol's own terms (RFC 6143):
// pixels in the format a viewer asked for, only the parts of the picture that changed, and
// those packed (ZRLE) for a viewer that takes it. No sockets here: remote_desktop_service.cc
// does the talking, and tests/unit/rfb_encode_test.cc unpacks what this packs.
//
// MIT License, (c) 2026 The FreeBSD-X Project.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace fbx::xserver::rfb {

// Encodings (RFC 6143, 7.7) and the one pseudo-encoding asked about.
constexpr int32_t kRaw = 0, kZrle = 16, kCursor = -239;

// A viewer's pixels (7.4): ours are 32 bits, little-endian, red at 16, green at 8, blue at 0.
struct PixelFormat {
    uint8_t  bpp = 32, depth = 24;
    bool     big_endian = false;
    uint16_t rmax = 255, gmax = 255, bmax = 255;
    uint8_t  rshift = 16, gshift = 8, bshift = 0;

    // SetPixelFormat's sixteen bytes. Nothing: one that can't be sent (a colour map, or
    // pixels that aren't 8, 16 or 32 bits).
    [[nodiscard]] static std::optional<PixelFormat> parse(const uint8_t raw[16]) noexcept;
    // ServerInit's sixteen bytes, of this one.
    void write(uint8_t raw[16]) const noexcept;

    [[nodiscard]] unsigned bytes() const noexcept { return bpp / 8u; }
    // The screen's own XRGB, byte for byte: nothing to convert.
    [[nodiscard]] bool ours() const noexcept;
    // An XRGB pixel's value in this format.
    [[nodiscard]] uint32_t value(uint32_t xrgb) const noexcept;
    // ZRLE's CPIXEL (7.7.6): three bytes where the colours fit in three of a pixel's four.
    [[nodiscard]] unsigned cpixelBytes() const noexcept;
    // Appends a pixel as it goes on the wire; `cpixel`: as a CPIXEL.
    void put(uint32_t xrgb, std::vector<uint8_t>& out, bool cpixel = false) const;
};

struct Rect {
    uint16_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect&) const = default;
};

// Where two pictures of the same size differ (XRGB, `stride` bytes a row): in tiles of 64
// by 64, those side by side joined, and the rows of them that match joined downwards.
// Nothing: they're the same.
[[nodiscard]] std::vector<Rect> changed(const uint8_t* now, const uint8_t* before, uint32_t width, uint32_t height, uint32_t stride);

// Appends `r` of the picture, Raw (7.7.1): each pixel in `format`.
void raw(const PixelFormat& format, const uint8_t* picture, uint32_t stride, Rect r, std::vector<uint8_t>& out);

// Appends a pointer's shape as the Cursor pseudo-encoding has it (7.8.1): its pixels in
// `format`, then a bit for each (a row begins a byte) that is set where the pointer is.
// `argb`: `w` by `h` with alpha, `stride` pixels a row; half see-through and more counts as there.
void cursor(const PixelFormat& format, const uint32_t* argb, uint32_t stride, uint32_t w, uint32_t h, std::vector<uint8_t>& out);

// ZRLE (7.7.6). One for a connection: its packed data is one zlib stream from start to end.
class Zrle {
public:
    Zrle();
    ~Zrle();
    Zrle(const Zrle&) = delete;
    Zrle& operator=(const Zrle&) = delete;

    // Appends `r` of the picture: the four bytes of its length, then the packed tiles.
    // False: it couldn't be packed (out of memory), and nothing was appended.
    [[nodiscard]] bool encode(const PixelFormat& format, const uint8_t* picture, uint32_t stride, Rect r, std::vector<uint8_t>& out);

private:
    struct Stream;
    std::unique_ptr<Stream> z_;
    std::vector<uint8_t>    tiles_;   // a rectangle's tiles, before packing
};

}  // namespace fbx::xserver::rfb
