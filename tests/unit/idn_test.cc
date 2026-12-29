// Domain names in other scripts, turned into what DNS takes: RFC 3492's own samples, and names
// as they're typed.
#include "shared/idn.h"

#include <gtest/gtest.h>
#include <random>

using fbx::shared::idn::toAscii;

TEST(Idn, NamesAsBrowsersSendThem) {
    EXPECT_EQ(toAscii("한국.kr"), "xn--3e0b707e.kr");
    EXPECT_EQ(toAscii("bücher.example"), "xn--bcher-kva.example");
    EXPECT_EQ(toAscii("BÜCHER.Example").value_or("").substr(0, 4), "xn--");   // (Ü isn't made small: see the header)
    EXPECT_EQ(toAscii("Example.COM"), "example.com");
    EXPECT_EQ(toAscii("例え.テスト"), "xn--r8jz45g.xn--zckzah");
    EXPECT_EQ(toAscii("münchen。de"), "xn--mnchen-3ya.de");          // (the full stop's other forms)
    EXPECT_EQ(toAscii("xn--3e0b707e.kr"), "xn--3e0b707e.kr");       // already so
    EXPECT_EQ(toAscii("localhost"), "localhost");
    EXPECT_EQ(toAscii("a.b."), "a.b.");
}

// RFC 3492 section 7.1: (A) Arabic, (B) Chinese, (L) Japanese, (S) "-> $1.00 <-".
TEST(Idn, TheRfcsSamples) {
    EXPECT_EQ(toAscii("ليهمابتكلموشعربي؟"), "xn--egbpdaj6bu4bxfgehfvwxn");
    EXPECT_EQ(toAscii("他们为什么不说中文"), "xn--ihqwcrb4cv8a8dqg056pqjye");
    EXPECT_EQ(toAscii("3年b組金八先生"), "xn--3b-ww4c5e180e575a65lsy2b");
    EXPECT_EQ(toAscii("-> $1.00 <-"), "-> $1.00 <-");
}

TEST(Idn, WhatIsntAName) {
    EXPECT_EQ(toAscii("\xff\xfe.kr"), std::nullopt);                // not UTF-8
    EXPECT_EQ(toAscii("\xed\xa0\x80.kr"), std::nullopt);            // a surrogate
    EXPECT_EQ(toAscii("\xc0\xae.kr"), std::nullopt);                // an overlong "."
    EXPECT_EQ(toAscii(std::string(64, 'a') + ".kr"), std::nullopt); // a label too long
    std::string long_korean;                                       // (thirty different ones: the same one repeated packs small)
    for (uint32_t i = 0; i < 30; ++i) {
        const uint32_t c = 0xAC00 + i * 389;
        long_korean += static_cast<char>(0xE0 | c >> 12);
        long_korean += static_cast<char>(0x80 | (c >> 6 & 0x3F));
        long_korean += static_cast<char>(0x80 | (c & 0x3F));
    }
    EXPECT_EQ(toAscii(long_korean + ".kr"), std::nullopt);
}

TEST(Idn, RandomBytes) {
    std::mt19937 rng(3);
    for (int i = 0; i < 20000; ++i) {
        std::string s(rng() % 40, '\0');
        for (auto& c : s) c = static_cast<char>(rng());
        (void)toAscii(s);
    }
}

TEST(Idn, WholeAddresses) {
    using fbx::shared::idn::urlToAscii;
    EXPECT_EQ(urlToAscii("https://한국.kr/길?q=한"), "https://xn--3e0b707e.kr/길?q=한");
    EXPECT_EQ(urlToAscii("https://user:pw@한국.kr:8443/a"), "https://user:pw@xn--3e0b707e.kr:8443/a");
    EXPECT_EQ(urlToAscii("http://%ED%95%9C%EA%B5%AD.kr/"), "http://xn--3e0b707e.kr/");
    EXPECT_EQ(urlToAscii("https://example.com/한"), "https://example.com/한");
    EXPECT_EQ(urlToAscii("https://[::1]:8080/x"), "https://[::1]:8080/x");
    EXPECT_EQ(urlToAscii("wss://예시.테스트"), "wss://xn--vv4b11d.xn--9t4b11yi5a");
    EXPECT_EQ(urlToAscii("not a url"), "not a url");
    EXPECT_EQ(urlToAscii("https://\xff.kr/"), "https://\xff.kr/");          // (unreadable: as it is)
}
