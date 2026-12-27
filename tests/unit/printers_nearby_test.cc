#include "xserver/printer_ops.h"
#include "xserver/printers_nearby.h"
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <poll.h>
#include <thread>
#include <unistd.h>

using namespace fbx::xserver;
using mdns::Record;

namespace {

std::vector<Record> says(const std::string& service, const std::string& label, uint16_t port, std::vector<std::string> txt, const std::string& address = "192.168.0.9") {
    const std::string full = label + "." + service;
    std::vector<Record> r;
    r.push_back({.name = service, .type = mdns::kTypePtr, .target = full});
    r.push_back({.name = full, .type = mdns::kTypeSrv, .target = "BRW1.local", .port = port});
    r.push_back({.name = full, .type = mdns::kTypeTxt, .txt = std::move(txt)});
    if (!address.empty()) r.push_back({.name = "BRW1.local", .type = mdns::kTypeA, .address = address});
    return r;
}
const std::vector<std::string> kGood{"txtvers=1", "rp=ipp/print", "ty=Brother HL-L2350DW", "note=Hall", "pdl=application/octet-stream,image/urf,image/pwg-raster", "Color=F", "Duplex=T", "UUID=e3248000-80ce-11db-8000-3c2af4aabbcc"};
bool home(const std::string& a) { return a.starts_with("192.168.0."); }

}  // namespace

TEST(PrintersNearby, WhatAPrinterSaysOfItself) {
    const auto all = printers::read(says("_ipp._tcp.local", "Brother HL-L2350DW series", 631, kGood), "192.168.0.9", home);
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("Brother HL-L2350DW series", all[0].name);
    EXPECT_EQ("Brother HL-L2350DW", all[0].model);
    EXPECT_EQ("Hall", all[0].place);
    EXPECT_EQ("ipp://192.168.0.9:631/ipp/print", all[0].uri);
    EXPECT_EQ("BRW1.local", all[0].host);
    EXPECT_FALSE(all[0].color);
    EXPECT_TRUE(all[0].two_sided);
}

TEST(PrintersNearby, OneThatCantBeUsedIsntShown) {
    const auto none = [](uint16_t port, std::vector<std::string> txt) { return printers::read(says("_ipp._tcp.local", "P", port, std::move(txt)), "192.168.0.9", home).empty(); };
    EXPECT_TRUE(none(0, kGood));                                              // takes no jobs so
    EXPECT_TRUE(none(631, {"rp=ipp/print", "pdl=application/vnd.hp-PCL"}));   // needs a driver
    EXPECT_TRUE(none(631, {"rp=ipp/print"}));
    EXPECT_TRUE(none(631, {"pdl=image/urf"}));                                // where?
    EXPECT_FALSE(none(631, {"rp=ipp/print", "pdl=text/plain, Application/PDF"}));
}

TEST(PrintersNearby, OnlyAnAddressOfThisNetwork) {
    const auto at = [](const std::string& said) {
        const auto all = printers::read(says("_ipp._tcp.local", "P", 631, kGood, said), "192.168.0.7", home);
        return all.empty() ? std::string{} : all[0].address;
    };
    EXPECT_EQ("192.168.0.9", at("192.168.0.9"));
    EXPECT_EQ("192.168.0.7", at("8.8.8.8"));          // who said it, then
    EXPECT_EQ("192.168.0.7", at(""));
    EXPECT_TRUE(printers::read(says("_ipp._tcp.local", "P", 631, kGood, ""), "nowhere", home).empty());
}

TEST(PrintersNearby, NothingButAPathGetsIntoTheAddress) {
    EXPECT_EQ("ipp/print", printers::queuePath("/ipp/print"));
    EXPECT_EQ("printers/Office-1", printers::queuePath("printers/Office-1"));
    for (const char* bad : {"", "/", "a b", "ipp/print?x=1", "a#b", "../etc", "a//b", "a\nb", "a%2fb", "a@b", "a:b"}) EXPECT_EQ("", printers::queuePath(bad)) << bad;
    EXPECT_EQ("", printers::queuePath(std::string(200, 'a')));
}

TEST(PrintersNearby, OnceAndEncryptedIfItCan) {
    std::vector<printers::Printer> all;
    printers::add(all, printers::read(says("_ipp._tcp.local", "P", 631, kGood), "192.168.0.9", home));
    printers::add(all, printers::read(says("_ipps._tcp.local", "P", 443, kGood), "192.168.0.9", home));
    printers::add(all, printers::read(says("_ipp._tcp.local", "P", 631, kGood), "192.168.0.9", home));
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("ipps://192.168.0.9:443/ipp/print", all[0].uri);
    printers::add(all, printers::read(says("_ipp._tcp.local", "P", 631, kGood, "192.168.0.10"), "192.168.0.10", home));
    EXPECT_EQ(2u, all.size());                         // another says it has the same name
}

TEST(PrintersNearby, AQueueNameCupsTakes) {
    const auto name = [](const std::string& shown, std::vector<std::string> taken = {}) { return printers::queueName({.name = shown}, taken); };
    EXPECT_EQ("Brother_HL-L2350DW_series", name("Brother HL-L2350DW series"));
    EXPECT_EQ("Office_2nd_floor", name("Office / 2nd floor"));
    EXPECT_EQ("Printer", name("프린터"));
    EXPECT_EQ("hidden", name("_hidden"));
    // Whatever it's called, and with a number after it, root's own check takes it.
    for (const std::string& shown : {std::string("_-_a"), std::string("-x"), std::string(200, 'q'), std::string("___")}) {
        const std::string one = name(shown), two = name(shown, {one});
        EXPECT_TRUE(printerops::queueName(one)) << one;
        EXPECT_TRUE(printerops::queueName(two)) << two;
        EXPECT_NE(one, two);
    }
    EXPECT_EQ("x", name("--x"));
    EXPECT_EQ("Office_3", name("Office", {"Office", "Office_2"}));
}

// The search itself, with a made-up printer on this computer. Nothing goes to the network.
TEST(PrintersNearby, AsksAndIsAnswered) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(a);
    ASSERT_EQ(0, ::bind(fd, reinterpret_cast<sockaddr*>(&a), n));
    ASSERT_EQ(0, ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n));
    ::setenv("FBX_NEARBY", (std::to_string(ntohs(a.sin_port)) + ",1").c_str(), 1);

    const auto u16 = [](std::string& s, unsigned v) { s += static_cast<char>(v >> 8); s += static_cast<char>(v & 255); };
    const auto named = [](std::initializer_list<std::string> parts) { std::string s; for (const auto& p : parts) { s += static_cast<char>(p.size()); s += p; } return s + std::string(1, 0); };
    const auto record = [&](std::string& s, const std::string& name, unsigned type, const std::string& data) {
        s += name;
        for (const unsigned v : {type, 1u, 0u, 10u, static_cast<unsigned>(data.size())}) u16(s, v);
        s += data;
    };
    const auto answer = [&](const std::string& question, bool right) {
        std::string s = question.substr(0, 2), srv, txt;
        if (!right) s[0] = static_cast<char>(s[0] ^ 1);          // another question's
        for (const unsigned v : {0x8400u, 0u, 3u, 0u, 0u}) u16(s, v);
        const std::string label = right ? "Hall Printer" : "Not asked", full = named({label, "_ipp", "_tcp", "local"});
        for (const unsigned v : {0u, 0u, 631u}) u16(srv, v);
        srv += named({"hall", "local"});
        for (const std::string t : {"rp=ipp/print", "pdl=image/urf", "Color=T"}) { txt += static_cast<char>(t.size()); txt += t; }
        record(s, named({"_ipp", "_tcp", "local"}), 12, full);
        record(s, full, 33, srv);
        record(s, full, 16, txt);
        return s;
    };
    std::atomic<bool> stop{false};
    std::atomic<int> asked{0};
    std::thread t([&] {
        while (!stop) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            char b[2048];
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            const ssize_t got = ::recvfrom(fd, b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &size);
            if (got < 12) continue;
            ++asked;
            for (const bool right : {false, true}) {
                const std::string s = answer({b, static_cast<size_t>(got)}, right);
                (void)::sendto(fd, s.data(), s.size(), 0, reinterpret_cast<sockaddr*>(&from), size);
            }
        }
    });
    int told = 0;
    const auto all = printers::look([&](const printers::Printer&) { ++told; });
    stop = true;
    t.join();
    ::close(fd);
    ::setenv("FBX_NEARBY", "none", 1);
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("Hall Printer", all[0].name);
    EXPECT_EQ("ipp://127.0.0.1:631/ipp/print", all[0].uri);
    EXPECT_EQ("hall.local", all[0].host);
    EXPECT_TRUE(all[0].color);
    EXPECT_EQ(2, asked) << "asked twice, and no more";
    EXPECT_EQ(1, told) << "told of once, though it answers twice";
    EXPECT_TRUE(printers::look().empty());                       // (none: nothing's asked)
}
