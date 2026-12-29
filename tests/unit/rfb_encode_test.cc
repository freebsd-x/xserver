// What the remote desktop sends (xserver/rfb_encode.h), unpacked here as a viewer would,
// by RFC 6143's description of it and not by the packer's own code.
//
// MIT License, (c) 2026 The FreeBSD-X Project.
#include "xserver/rfb_encode.h"

#include <cstring>
#include <gtest/gtest.h>
#include <random>
#include <zlib.h>

using namespace fbx::xserver::rfb;

namespace {

constexpr uint8_t kOurs[16] = {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
constexpr uint8_t kRgb565[16] = {16, 16, 0, 1, 0, 31, 0, 63, 0, 31, 11, 5, 0, 0, 0, 0};
constexpr uint8_t kBigBgr[16] = {32, 24, 1, 1, 0, 255, 0, 255, 0, 255, 0, 8, 16, 0, 0, 0};       // big-endian, red lowest
constexpr uint8_t kHigh[16] = {32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 24, 16, 8, 0, 0, 0};        // colours in the high three bytes
constexpr uint8_t kBgr233[16] = {8, 8, 0, 1, 0, 7, 0, 7, 0, 3, 0, 3, 6, 0, 0, 0};

// A picture of `w` by `h`: XRGB, four bytes a pixel, with `pad` unused bytes after each row.
struct Picture {
    uint32_t w, h, stride;
    std::vector<uint8_t> bytes;
    Picture(uint32_t w_, uint32_t h_, uint32_t pad = 0) : w(w_), h(h_), stride(w_ * 4 + pad), bytes(static_cast<size_t>(stride) * h_, 0) {}
    void set(uint32_t x, uint32_t y, uint32_t xrgb) { std::memcpy(bytes.data() + static_cast<size_t>(y) * stride + x * 4, &xrgb, 4); }
    [[nodiscard]] uint32_t at(uint32_t x, uint32_t y) const {
        uint32_t p;
        std::memcpy(&p, bytes.data() + static_cast<size_t>(y) * stride + x * 4, 4);
        return p & 0xffffff;
    }
};

// A pixel's value from its bytes on the wire: `n` of them, as a PIXEL or (three of four) a CPIXEL.
uint32_t valueOf(const PixelFormat& f, const uint8_t* b, unsigned n) {
    if (f.bpp == 8) return b[0];
    if (f.bpp == 16) return f.big_endian ? b[0] << 8 | b[1] : b[1] << 8 | b[0];
    if (n == 4) return f.big_endian ? static_cast<uint32_t>(b[0]) << 24 | b[1] << 16 | b[2] << 8 | b[3] : static_cast<uint32_t>(b[3]) << 24 | b[2] << 16 | b[1] << 8 | b[0];
    // A CPIXEL: the three bytes the colours are in, in the pixel's byte order.
    const uint32_t most = static_cast<uint32_t>(f.rmax) << f.rshift | static_cast<uint32_t>(f.gmax) << f.gshift | static_cast<uint32_t>(f.bmax) << f.bshift;
    const uint32_t three = f.big_endian ? static_cast<uint32_t>(b[0]) << 16 | b[1] << 8 | b[2] : static_cast<uint32_t>(b[2]) << 16 | b[1] << 8 | b[0];
    return most < (1u << 24) ? three : three << 8;
}

// Unpacks ZRLE rectangles, one connection's: a zlib stream that goes on from one to the next.
struct Viewer {
    z_stream z{};
    Viewer() { EXPECT_EQ(inflateInit(&z), Z_OK); }
    ~Viewer() { inflateEnd(&z); }

    // The pixel values of `r` (a row after another) from `data`: its length and packed tiles.
    std::vector<uint32_t> unpack(const PixelFormat& f, Rect r, const std::vector<uint8_t>& data) {
        EXPECT_GE(data.size(), 4u);
        const uint32_t length = static_cast<uint32_t>(data[0]) << 24 | data[1] << 16 | data[2] << 8 | data[3];
        EXPECT_EQ(length, data.size() - 4);
        std::vector<uint8_t> tiles(static_cast<size_t>(r.w) * r.h * 4 + 4096 + (static_cast<size_t>(r.w) / 64 + 1) * (r.h / 64 + 1) * 70);
        z.next_in = const_cast<Bytef*>(data.data() + 4);
        z.avail_in = length;
        z.next_out = tiles.data();
        z.avail_out = static_cast<uInt>(tiles.size());
        const int done = inflate(&z, Z_SYNC_FLUSH);
        EXPECT_TRUE(done == Z_OK || done == Z_BUF_ERROR) << done;
        EXPECT_EQ(z.avail_in, 0u);
        tiles.resize(tiles.size() - z.avail_out);

        const unsigned cp = f.cpixelBytes();
        std::vector<uint32_t> out(static_cast<size_t>(r.w) * r.h, 0xdeadbeef);
        size_t at = 0;
        const auto need = [&](size_t n) { EXPECT_LE(at + n, tiles.size()); return at + n <= tiles.size(); };
        for (uint32_t ty = 0; ty < r.h; ty += 64)
            for (uint32_t tx = 0; tx < r.w; tx += 64) {
                const uint32_t tw = std::min<uint32_t>(64, r.w - tx), th = std::min<uint32_t>(64, r.h - ty);
                if (!need(1)) return out;
                const uint8_t kind = tiles[at++];
                if (kind == 0) {
                    if (!need(static_cast<size_t>(tw) * th * cp)) return out;
                    for (uint32_t y = 0; y < th; ++y)
                        for (uint32_t x = 0; x < tw; ++x, at += cp) out[static_cast<size_t>(ty + y) * r.w + tx + x] = valueOf(f, &tiles[at], cp);
                } else if (kind == 1) {
                    if (!need(cp)) return out;
                    const uint32_t v = valueOf(f, &tiles[at], cp);
                    at += cp;
                    for (uint32_t y = 0; y < th; ++y)
                        for (uint32_t x = 0; x < tw; ++x) out[static_cast<size_t>(ty + y) * r.w + tx + x] = v;
                } else if (kind >= 2 && kind <= 16) {
                    if (!need(static_cast<size_t>(kind) * cp)) return out;
                    std::vector<uint32_t> palette;
                    for (unsigned i = 0; i < kind; ++i, at += cp) palette.push_back(valueOf(f, &tiles[at], cp));
                    const unsigned bits = kind == 2 ? 1 : kind <= 4 ? 2 : 4;
                    const size_t row = (static_cast<size_t>(tw) * bits + 7) / 8;
                    if (!need(row * th)) return out;
                    for (uint32_t y = 0; y < th; ++y, at += row)
                        for (uint32_t x = 0; x < tw; ++x) {
                            const unsigned bit = x * bits;
                            const unsigned index = (tiles[at + bit / 8] >> (8 - bits - bit % 8)) & ((1u << bits) - 1);
                            EXPECT_LT(index, palette.size());
                            out[static_cast<size_t>(ty + y) * r.w + tx + x] = palette[index % palette.size()];
                        }
                } else {
                    ADD_FAILURE() << "a tile of a kind that's never sent: " << static_cast<int>(kind);
                    return out;
                }
            }
        EXPECT_EQ(at, tiles.size()) << "bytes left over after the last tile";
        return out;
    }
};

// A picture with every kind of tile: flat, two colours, a few, sixteen, and noise.
Picture mixed(uint32_t w, uint32_t h, uint32_t pad, unsigned seed) {
    Picture p(w, h, pad);
    std::mt19937 rng(seed);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t tile = (x / 64 + y / 64 * 5) % 6;
            uint32_t c = 0x204060;
            if (tile == 1) c = (x + y) % 2 ? 0xffffff : 0x000000;
            else if (tile == 2) c = 0x110000 * ((x / 3) % 3) + 0x0000ff;
            else if (tile == 3) c = 0x0f0f0f * ((x + y * 7) % 16);
            else if (tile == 4) c = rng() & 0xffffff;
            else if (tile == 5) c = 0x010203 * ((x * y) % 5);
            p.set(x, y, c);
        }
    return p;
}

void expectSame(const PixelFormat& f, const Picture& p, Rect r, const std::vector<uint32_t>& got) {
    ASSERT_EQ(got.size(), static_cast<size_t>(r.w) * r.h);
    for (uint32_t y = 0; y < r.h; ++y)
        for (uint32_t x = 0; x < r.w; ++x)
            ASSERT_EQ(got[static_cast<size_t>(y) * r.w + x], f.value(p.at(r.x + x, r.y + y))) << "at " << r.x + x << "," << r.y + y;
}

}  // namespace

TEST(RfbEncode, PixelFormatsAreReadAndRefused) {
    const auto ours = PixelFormat::parse(kOurs);
    ASSERT_TRUE(ours);
    EXPECT_TRUE(ours->ours());
    EXPECT_EQ(ours->value(0x123456), 0x123456u);
    uint8_t back[16];
    PixelFormat{}.write(back);
    EXPECT_EQ(std::memcmp(back, kOurs, 16), 0);

    const auto rgb565 = PixelFormat::parse(kRgb565);
    ASSERT_TRUE(rgb565);
    EXPECT_FALSE(rgb565->ours());
    EXPECT_EQ(rgb565->value(0xffffff), 0xffffu);
    EXPECT_EQ(rgb565->value(0xff0000), 0xf800u);
    EXPECT_EQ(rgb565->value(0x0000ff), 0x001fu);

    uint8_t map[16];
    std::memcpy(map, kOurs, 16);
    map[3] = 0;                                    // a colour map
    EXPECT_FALSE(PixelFormat::parse(map));
    std::memcpy(map, kOurs, 16);
    map[0] = 24;                                   // three bytes a pixel: not in the protocol
    EXPECT_FALSE(PixelFormat::parse(map));
    std::memcpy(map, kOurs, 16);
    map[10] = 40;                                  // red shifted out of the pixel
    EXPECT_FALSE(PixelFormat::parse(map));
    std::memcpy(map, kRgb565, 16);
    map[10] = 12;                                  // red's five bits don't fit above bit 12
    EXPECT_FALSE(PixelFormat::parse(map));
    std::memcpy(map, kOurs, 16);
    map[5] = 0;                                    // no red at all
    EXPECT_FALSE(PixelFormat::parse(map));
}

TEST(RfbEncode, PixelsGoOnTheWireInTheViewersOrder) {
    std::vector<uint8_t> out;
    PixelFormat::parse(kOurs)->put(0x112233, out);
    EXPECT_EQ(out, (std::vector<uint8_t>{0x33, 0x22, 0x11, 0x00}));
    out.clear();
    PixelFormat::parse(kOurs)->put(0x112233, out, true);          // CPIXEL: the low three
    EXPECT_EQ(out, (std::vector<uint8_t>{0x33, 0x22, 0x11}));
    out.clear();
    PixelFormat::parse(kBigBgr)->put(0x112233, out);              // value 0x00332211, high byte first
    EXPECT_EQ(out, (std::vector<uint8_t>{0x00, 0x33, 0x22, 0x11}));
    out.clear();
    PixelFormat::parse(kBigBgr)->put(0x112233, out, true);
    EXPECT_EQ(out, (std::vector<uint8_t>{0x33, 0x22, 0x11}));
    out.clear();
    PixelFormat::parse(kHigh)->put(0x112233, out, true);          // value 0x11223300: the high three, low first
    EXPECT_EQ(out, (std::vector<uint8_t>{0x33, 0x22, 0x11}));
    out.clear();
    PixelFormat::parse(kRgb565)->put(0xff0000, out);
    EXPECT_EQ(out, (std::vector<uint8_t>{0x00, 0xf8}));
    EXPECT_EQ(PixelFormat::parse(kRgb565)->cpixelBytes(), 2u);
    EXPECT_EQ(PixelFormat::parse(kBgr233)->cpixelBytes(), 1u);
    EXPECT_EQ(PixelFormat::parse(kHigh)->cpixelBytes(), 3u);
}

TEST(RfbEncode, RawIsEveryPixelOfTheRectangle) {
    const Picture p = mixed(150, 90, 12, 1);
    for (const uint8_t* raw_format : {kOurs, kRgb565, kBigBgr, kBgr233}) {
        const PixelFormat f = *PixelFormat::parse(raw_format);
        const Rect r{13, 7, 100, 70};
        std::vector<uint8_t> out;
        raw(f, p.bytes.data(), p.stride, r, out);
        ASSERT_EQ(out.size(), static_cast<size_t>(r.w) * r.h * f.bytes());
        std::vector<uint32_t> got;
        for (size_t i = 0; i < out.size(); i += f.bytes()) got.push_back(valueOf(f, &out[i], f.bytes()));
        expectSame(f, p, r, got);
    }
}

TEST(RfbEncode, ZrleUnpacksToThePicture) {
    for (const uint8_t* raw_format : {kOurs, kRgb565, kBigBgr, kHigh, kBgr233}) {
        const PixelFormat f = *PixelFormat::parse(raw_format);
        Zrle packer;
        Viewer viewer;
        // Several rectangles through one stream, as a connection's are: whole tiles, parts
        // of them at the edges, one of a single pixel.
        const Picture p = mixed(330, 200, 8, 2);
        for (const Rect r : {Rect{0, 0, 330, 200}, Rect{64, 64, 128, 64}, Rect{5, 9, 131, 77}, Rect{329, 199, 1, 1}, Rect{0, 0, 330, 200}}) {
            std::vector<uint8_t> out;
            ASSERT_TRUE(packer.encode(f, p.bytes.data(), p.stride, r, out));
            expectSame(f, p, r, viewer.unpack(f, r, out));
        }
    }
}

TEST(RfbEncode, ZrleMakesAPlainScreenSmall) {
    Picture p(1920, 1080);
    for (uint32_t y = 0; y < p.h; ++y)
        for (uint32_t x = 0; x < p.w; ++x) p.set(x, y, y < 1024 ? 0x101828 : 0x202020);
    Zrle packer;
    std::vector<uint8_t> out;
    ASSERT_TRUE(packer.encode(PixelFormat{}, p.bytes.data(), p.stride, {0, 0, 1920, 1080}, out));
    EXPECT_LT(out.size(), 4096u) << "a screen of two colours, against 8 MB as it is";
    Viewer viewer;
    expectSame(PixelFormat{}, p, {0, 0, 1920, 1080}, viewer.unpack(PixelFormat{}, {0, 0, 1920, 1080}, out));
}

TEST(RfbEncode, APointerIsItsPixelsAndWhereItIs) {
    // Ten by three, in a buffer of twelve a row: see-through, half there, and all there.
    std::vector<uint32_t> argb(12 * 3, 0);
    argb[0] = 0xffffffff;                          // white
    argb[1] = 0x80800000;                          // red, dimmed by its alpha: full red, and there
    argb[2] = 0x7f7f7f7f;                          // under half: not there
    argb[9] = 0xff000000;                          // black, the last of the row
    argb[12 * 2 + 8] = 0xff0000ff;                 // blue, the first of a second byte
    argb[10] = 0xffffffff;                         // (past the ten: not the pointer's)
    const PixelFormat f = *PixelFormat::parse(kRgb565);
    std::vector<uint8_t> out;
    cursor(f, argb.data(), 12, 10, 3, out);
    ASSERT_EQ(out.size(), 10u * 3 * 2 + 2 * 3);
    EXPECT_EQ(valueOf(f, &out[0], 2), 0xffffu);
    EXPECT_EQ(valueOf(f, &out[2], 2), 0xf800u);
    EXPECT_EQ(valueOf(f, &out[(2 * 10 + 8) * 2], 2), 0x001fu);
    EXPECT_EQ(std::vector<uint8_t>(out.begin() + 60, out.end()), (std::vector<uint8_t>{0xc0, 0x40, 0x00, 0x00, 0x00, 0x80}));
}

TEST(RfbEncode, CutTextIsLatin1AndTheDesktopsIsUtf8) {
    EXPECT_EQ(fromLatin1("caf\xe9\r\nna\xefve\rend"), "caf\xc3\xa9\nna\xc3\xafve\nend");
    EXPECT_EQ(fromLatin1(std::string_view("ab\0cd", 5)), "ab");
    EXPECT_EQ(toLatin1("caf\xc3\xa9 \xc2\xa9"), "caf\xe9 \xa9");
    // Korean and an emoji aren't in it: a question mark each, not one for every byte.
    EXPECT_EQ(toLatin1("a\xed\x95\x9c\xea\xb8\x80z \xf0\x9f\x98\x80!"), "a??z ?!");
    EXPECT_EQ(toLatin1("\xc3"), "?");                // (cut off in a character)
    EXPECT_EQ(fromLatin1(toLatin1("d\xc3\xa9j\xc3\xa0\nvu")), "d\xc3\xa9j\xc3\xa0\nvu");
}

TEST(RfbEncode, PackedTextIsUnpackedAsAViewerWould) {
    const std::string korean = "\xed\x95\x9c\xea\xb8\x80\nsecond line\n";
    const std::vector<uint8_t> packed = packText(korean);
    ASSERT_FALSE(packed.empty());
    // By zlib alone: the length, the text with CR LF, a NUL that the length counts.
    std::vector<uint8_t> plain(256);
    uLongf got = plain.size();
    ASSERT_EQ(uncompress(plain.data(), &got, packed.data(), packed.size()), Z_OK);
    const std::string wire = "\xed\x95\x9c\xea\xb8\x80\r\nsecond line\r\n";
    ASSERT_EQ(got, 4 + wire.size() + 1);
    EXPECT_EQ((plain[0] << 24 | plain[1] << 16 | plain[2] << 8 | plain[3]), static_cast<int>(wire.size() + 1));
    EXPECT_EQ(std::string(plain.begin() + 4, plain.begin() + 4 + static_cast<std::ptrdiff_t>(wire.size())), wire);
    EXPECT_EQ(plain[4 + wire.size()], 0);

    EXPECT_EQ(unpackText(kClipProvide | kClipText, packed.data(), packed.size()), korean);
    EXPECT_EQ(unpackText(kClipProvide | kClipText, packText("").data(), packText("").size()), "");
    EXPECT_FALSE(unpackText(kClipProvide | 2, packed.data(), packed.size())) << "no text in it";
    EXPECT_FALSE(unpackText(kClipProvide | kClipText, packed.data(), packed.size() / 2)) << "cut short";
    std::vector<uint8_t> bad = packed;
    bad[bad.size() / 2] ^= 0x55;
    bad[2] ^= 0xff;
    (void)unpackText(kClipProvide | kClipText, bad.data(), bad.size());   // (must not crash or run on)

    // One that's flushed and not ended, as some viewers send, with another format after it.
    const std::string two = std::string("\0\0\0\x03hi\0\0\0\0\x02xy", 13);
    z_stream z{};
    ASSERT_EQ(deflateInit(&z, Z_DEFAULT_COMPRESSION), Z_OK);
    std::vector<uint8_t> open(128);
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(two.data()));
    z.avail_in = static_cast<uInt>(two.size());
    z.next_out = open.data();
    z.avail_out = static_cast<uInt>(open.size());
    ASSERT_EQ(deflate(&z, Z_SYNC_FLUSH), Z_OK);
    open.resize(open.size() - z.avail_out);
    deflateEnd(&z);
    EXPECT_EQ(unpackText(kClipProvide | kClipText | 2, open.data(), open.size()), "hi");

    // One that says it's larger than is taken: refused before any of it is unpacked.
    const std::string huge = std::string("\x7f\xff\xff\xff", 4) + std::string(100, 'x');
    uLongf n = compressBound(huge.size());
    std::vector<uint8_t> bomb(n);
    ASSERT_EQ(compress(bomb.data(), &n, reinterpret_cast<const Bytef*>(huge.data()), huge.size()), Z_OK);
    EXPECT_FALSE(unpackText(kClipProvide | kClipText, bomb.data(), n));
}

TEST(RfbEncode, OnlyWhatChangedIsFound) {
    const Picture before = mixed(300, 200, 4, 3);
    Picture now = before;
    EXPECT_TRUE(changed(now.bytes.data(), before.bytes.data(), 300, 200, now.stride).empty());

    now.set(70, 10, 0xabcdef);                     // one tile
    EXPECT_EQ(changed(now.bytes.data(), before.bytes.data(), 300, 200, now.stride), (std::vector<Rect>{{64, 0, 64, 64}}));

    now.set(130, 20, 0xabcdef);                    // the one beside it: joined
    EXPECT_EQ(changed(now.bytes.data(), before.bytes.data(), 300, 200, now.stride), (std::vector<Rect>{{64, 0, 128, 64}}));

    now.set(70, 100, 0xabcdef);                    // and the two under them: joined downwards
    now.set(190, 127, 0xabcdef);
    EXPECT_EQ(changed(now.bytes.data(), before.bytes.data(), 300, 200, now.stride), (std::vector<Rect>{{64, 0, 128, 128}}));

    now.set(299, 199, 0xabcdef);                   // the last pixel: the corner's part of a tile
    EXPECT_EQ(changed(now.bytes.data(), before.bytes.data(), 300, 200, now.stride),
              (std::vector<Rect>{{64, 0, 128, 128}, {256, 192, 44, 8}}));

    // (What's after a row's pixels isn't the picture's.)
    Picture padded = before;
    padded.bytes[300 * 4 + 1] ^= 0xff;
    EXPECT_TRUE(changed(padded.bytes.data(), before.bytes.data(), 300, 200, padded.stride).empty());
}
