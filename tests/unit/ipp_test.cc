// IPP's messages and the raster pages, written and read back; and what a printer might
// send that doesn't add up, refused without reading past its end.
#include "xserver/ipp.h"
#include "xserver/print_raster.h"

#include <gtest/gtest.h>
#include <random>

using namespace fbx::xserver;

TEST(Ipp, ARequestReadsBackAsWritten) {
    auto m = ipp::request(ipp::PrintJob, 7, "ipp://192.168.0.9:631/ipp/print", "sam");
    m.add(ipp::Group::Operation, ipp::Tag::MimeType, "document-format", std::string("application/pdf"))
     .add(ipp::Group::Job, ipp::Tag::Integer, "copies", 3)
     .add(ipp::Group::Job, ipp::Tag::Keyword, "sides", std::string("two-sided-long-edge"))
     .range(ipp::Group::Job, "page-ranges", 2, 5)
     .add(ipp::Group::Job, ipp::Tag::Boolean, "x-flag", 1)
     .add(ipp::Group::Job, ipp::Tag::Keyword, "two", std::vector<std::string>{"a", "b"});
    const std::string bytes = ipp::encode(m) + "%PDF-1.7";
    size_t end = 0;
    const auto back = ipp::decode(bytes, &end);
    ASSERT_TRUE(back);
    EXPECT_EQ(bytes.substr(end), "%PDF-1.7");
    EXPECT_EQ(back->code, ipp::PrintJob);
    EXPECT_EQ(back->request, 7u);
    EXPECT_EQ(back->text("printer-uri"), "ipp://192.168.0.9:631/ipp/print");
    EXPECT_EQ(back->text("requesting-user-name"), "sam");
    EXPECT_EQ(back->integer("copies"), 3);
    EXPECT_EQ(back->text("sides"), "two-sided-long-edge");
    const auto* r = back->find("page-ranges");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->values.at(0).a, 2);
    EXPECT_EQ(r->values.at(0).b, 5);
    EXPECT_EQ(back->integer("x-flag"), 1);
    EXPECT_EQ(back->texts("two"), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(back->find("copies")->group, ipp::Group::Job);
    EXPECT_EQ(back->find("copies", ipp::Group::Operation), nullptr);
}

// A printer's answer, as one sends it: a status, a text with its language, a resolution,
// and media-col-database's collections, which are read past.
TEST(Ipp, APrintersAnswer) {
    std::string b = {2, 0, 0, 0, 0, 0, 0, 9, 0x01};
    const auto attr = [&](uint8_t tag, std::string_view name, std::string_view value) {
        b += static_cast<char>(tag);
        b += static_cast<char>(name.size() >> 8); b += static_cast<char>(name.size());
        b += name;
        b += static_cast<char>(value.size() >> 8); b += static_cast<char>(value.size());
        b += value;
    };
    attr(0x47, "attributes-charset", "utf-8");
    b += 0x04;
    attr(0x23, "printer-state", std::string("\0\0\0\3", 4));
    attr(0x35, "printer-info", std::string("\0\2en\0\6Office", 12));
    attr(0x49, "document-format-supported", "application/pdf");
    attr(0x49, "", "image/pwg-raster");
    attr(0x32, "pwg-raster-document-resolution-supported", std::string("\0\0\1\x2c\0\0\1\x2c\3", 9));
    attr(0x34, "media-col-database", "");
    attr(0x4A, "", "media-size");
    attr(0x34, "", "");
    attr(0x4A, "", "x-dimension");
    attr(0x21, "", std::string("\0\0\x52\x08", 4));
    attr(0x37, "", "");
    attr(0x37, "", "");
    attr(0x34, "", "");                                  // a second value of the same
    attr(0x37, "", "");
    attr(0x44, "sides-supported", "one-sided");
    b += 0x03;
    const auto m = ipp::decode(b);
    ASSERT_TRUE(m);
    EXPECT_TRUE(ipp::ok(m->code));
    EXPECT_EQ(m->integer("printer-state"), ipp::Idle);
    EXPECT_EQ(m->text("printer-info"), "Office");
    EXPECT_TRUE(m->has("document-format-supported", "image/pwg-raster"));
    EXPECT_EQ(m->find("pwg-raster-document-resolution-supported")->values.at(0).a, 300);
    EXPECT_TRUE(m->find("media-col-database"));
    EXPECT_EQ(m->text("sides-supported"), "one-sided");     // (after the collections, not lost in them)
    EXPECT_FALSE(m->find("x-dimension"));
}

TEST(Ipp, WhatDoesntAddUpIsNoMessage) {
    const std::string good = ipp::encode(ipp::request(ipp::GetPrinterAttributes, 1, "ipp://10.0.0.2:631/ipp/print", "a"));
    ASSERT_TRUE(ipp::decode(good));
    for (size_t n = 0; n < good.size(); ++n) EXPECT_FALSE(ipp::decode(good.substr(0, n))) << n;   // cut anywhere
    std::string wrong = good;
    wrong[0] = 9;
    EXPECT_FALSE(ipp::decode(wrong));                             // no such version
    std::string integer = {2, 0, 0, 0, 0, 0, 0, 1, 0x04, 0x21, 0, 1, 'n', 0, 3, 0, 0, 1, 0x03};
    EXPECT_FALSE(ipp::decode(integer));                           // an integer of three bytes
    std::string before = {2, 0, 0, 0, 0, 0, 0, 1, 0x21, 0, 1, 'n', 0, 4, 0, 0, 0, 1, 0x03};
    EXPECT_FALSE(ipp::decode(before));                            // a value before any group
    std::string unended = {2, 0, 0, 0, 0, 0, 0, 1, 0x04, 0x34, 0, 1, 'c', 0, 0, 0x03};
    EXPECT_FALSE(ipp::decode(unended));                           // a collection never ended
}

// Random bytes, and good messages with random bytes changed: never a read past the end
// (run under ASan, that would show), and never an endless loop.
TEST(Ipp, RandomBytes) {
    std::mt19937 rng(42);
    auto m = ipp::request(ipp::PrintJob, 3, "ipp://10.0.0.2:631/ipp/print", "someone");
    m.add(ipp::Group::Job, ipp::Tag::Keyword, "media", std::string("iso_a4_210x297mm"));
    const std::string good = ipp::encode(m);
    for (int i = 0; i < 20000; ++i) {
        std::string s = good;
        for (int k = 0; k < 1 + i % 5; ++k) s[rng() % s.size()] = static_cast<char>(rng());
        (void)ipp::decode(s);
        std::string r(rng() % 200, '\0');
        for (auto& c : r) c = static_cast<char>(rng());
        if (r.size() > 2) r[0] = 2;
        (void)ipp::decode(r);
    }
}

TEST(Raster, LinesReadBackAsWritten) {
    std::mt19937 rng(7);
    for (uint32_t channels : {1u, 3u}) {
        for (int i = 0; i < 500; ++i) {
            const uint32_t width = 1 + rng() % 700;
            std::vector<uint8_t> px(width * channels);
            // Runs and noise mixed, as a page has them.
            for (uint32_t x = 0; x < width; ++x) {
                const bool run = (x / (1 + rng() % 40)) % 2;
                for (uint32_t c = 0; c < channels; ++c) px[x * channels + c] = run ? 0xFF : static_cast<uint8_t>(rng() % 3);
            }
            std::string out;
            raster::line(out, px.data(), width, channels, 1 + i % 256);
            std::string back;
            uint32_t repeat = 0;
            ASSERT_EQ(raster::unline(out, width, channels, back, repeat), out.size());
            EXPECT_EQ(repeat, 1u + i % 256);
            ASSERT_EQ(back, std::string(px.begin(), px.end()));
            for (size_t k = 1; k < out.size(); ++k)
                ASSERT_NE(static_cast<uint8_t>(out[k]), 128) << "PWG has no 128";
        }
    }
}

TEST(Raster, AWhitePageIsSmall) {
    raster::Page p{.width = 2550, .height = 3300, .dpi = 300, .channels = 3, .pages = 1, .width_pt = 612, .height_pt = 792,
                   .size_name = "na_letter_8.5x11in"};
    std::vector<uint8_t> white(static_cast<size_t>(p.width) * p.height * 3, 0xFF);
    const std::string page = raster::page(raster::Kind::Pwg, p, white.data());
    EXPECT_LT(page.size(), 1796u + 13 * 90);                       // 3300 lines: 13 of 256, each a few runs
    EXPECT_EQ(page.substr(0, 9), "PwgRaster");
    const auto be = [&](size_t at) { return static_cast<uint32_t>(static_cast<uint8_t>(page[at])) << 24 | static_cast<uint8_t>(page[at + 1]) << 16 |
                                            static_cast<uint8_t>(page[at + 2]) << 8 | static_cast<uint8_t>(page[at + 3]); };
    EXPECT_EQ(be(372), 2550u);
    EXPECT_EQ(be(376), 3300u);
    EXPECT_EQ(be(392), 2550u * 3);
    EXPECT_EQ(be(400), 19u);
    EXPECT_EQ(page.substr(1732, 18), "na_letter_8.5x11in");
    EXPECT_EQ(raster::begin(raster::Kind::Pwg, 1), "RaS2");
    const std::string urf = raster::begin(raster::Kind::Urf, 2);
    EXPECT_EQ(urf.size(), 12u);
    EXPECT_EQ(urf.substr(0, 7), "UNIRAST");
    EXPECT_EQ(urf[11], 2);
    EXPECT_EQ(raster::header(raster::Kind::Urf, p).size(), 32u);
}
