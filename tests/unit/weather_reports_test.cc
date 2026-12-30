// The reports kept on disk, with a made-up wttr.in.
#include "xserver/weather_reports.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

using fbx::xserver::WeatherReports;
namespace fs = std::filesystem;

namespace {
struct Reports : ::testing::Test {
    std::string dir;
    std::vector<std::string> asked;
    bool online = true;
    std::optional<WeatherReports> r;
    void SetUp() override {
        std::string p = "/tmp/fbx-weather-XXXXXX";
        ASSERT_TRUE(::mkdtemp(p.data()));
        dir = p;
        make();
    }
    void make() {
        r.emplace(dir + "/w", [this](const std::string& url) { asked.push_back(url); return online ? "{\"current_condition\":" + std::to_string(asked.size()) + "}" : std::string{}; });
    }
    void TearDown() override { fs::remove_all(dir); }
};
}  // namespace

TEST_F(Reports, AsksOnceAndKeepsIt) {
    EXPECT_EQ("{\"current_condition\":1}", r->get("서울", 1000, 1800).json);
    EXPECT_EQ("https://wttr.in/%EC%84%9C%EC%9A%B8?format=j1", asked.at(0));
    EXPECT_EQ(1000, r->get("서울", 2799, 1800).when);
    EXPECT_EQ(1u, asked.size());
    EXPECT_EQ("{\"current_condition\":2}", r->get("서울", 2800, 1800).json);
    (void)r->get("auto", 1000, 1800);
    EXPECT_EQ("https://wttr.in/?format=j1", asked.back());
}

TEST_F(Reports, WithNoConnectionTheLastOne) {
    (void)r->get("Busan", 1000, 1800);
    make();                                                 // started again
    online = false;
    const auto got = r->get("Busan", 90000, 1800);
    EXPECT_EQ("{\"current_condition\":1}", got.json);
    EXPECT_EQ(1000, got.when);
    EXPECT_TRUE(got.tried);
    EXPECT_TRUE(r->get("Jeju", 90000, 1800).json.empty());
    online = true;
    EXPECT_FALSE(r->get("Busan", 90001, 1800).tried);
}

TEST_F(Reports, KeepsNoMoreThanAFew) {
    for (int i = 0; i < 40; ++i) (void)r->get("City " + std::string(1 + i % 7, 'a') + std::to_string(i), 1000, 1800);
    EXPECT_EQ(16, std::distance(fs::directory_iterator(dir + "/w"), fs::directory_iterator{}));
}

TEST_F(Reports, DamagedFilesAreFetchedAgain) {
    (void)r->get("Busan", 1000, 1800);
    for (const auto& e : fs::directory_iterator(dir + "/w")) std::ofstream(e.path()) << "rubbish";
    EXPECT_EQ("{\"current_condition\":2}", r->get("Busan", 1001, 1800).json);
}

// Six places with each answer taking 0.2 s, and each asked for twice at the same time.
TEST_F(Reports, PlacesAreFetchedBesideEachOther) {
    std::atomic<int> now{0}, most{0}, asked_for{0};
    WeatherReports slow(dir + "/s", [&](const std::string&) {
        const int n = ++now;
        for (int m = most; n > m && !most.compare_exchange_weak(m, n);) {}
        ++asked_for;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        --now;
        return std::string("{\"current_condition\":1}");
    });
    std::atomic<int> came{0};
    std::vector<std::thread> all;
    for (int i = 0; i < 12; ++i)
        all.emplace_back([&, i] { if (!slow.get("City " + std::to_string(i % 6), 1000, 1800).json.empty()) ++came; });
    for (auto& t : all) t.join();
    EXPECT_EQ(12, came);
    EXPECT_EQ(6, asked_for);                                // the second finds the first one's
    EXPECT_EQ(4, most);                                     // (and wttr.in isn't asked for all at once)
}

TEST_F(Reports, OneThatDidntComeIsntWaitedForTwice) {
    std::atomic<int> asked_for{0};
    WeatherReports none(dir + "/n", [&](const std::string&) -> std::string {
        ++asked_for;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        throw std::runtime_error("no connection");
    });
    std::vector<std::thread> all;
    std::atomic<int> tried{0};
    for (int i = 0; i < 5; ++i) all.emplace_back([&] { if (none.get("Busan", 1000, 1800).tried) ++tried; });
    for (auto& t : all) t.join();
    EXPECT_EQ(5, tried);
    EXPECT_EQ(1, asked_for);
    EXPECT_TRUE(none.get("Busan", 1000, 1800).tried);       // asked for later: tried again
    EXPECT_EQ(2, asked_for);
}

TEST(Places, WhatMayBeAsked) {
    EXPECT_EQ("서울 마포구", WeatherReports::place(" 서울 마포구 "));
    EXPECT_EQ("St. John's, Canada", WeatherReports::place("St. John's, Canada"));
    EXPECT_EQ("help", WeatherReports::place(":help"));
    EXPECT_EQ("etcpasswdx1", WeatherReports::place("../etc/passwd?x=1\n"));
    EXPECT_EQ("auto", WeatherReports::place("\xff\xfe//"));
    EXPECT_LE(WeatherReports::place(std::string(500, 'x')).size(), 90u);
}
