// The computers nearby (nearby.h): the readers of what anybody on the network may send, and
// the search, with made-up computers on this one. Nothing goes to the network.
#include "xserver/nearby.h"
#include "xserver/share_names.h"
#include "xserver/ws_discovery.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace fbx::xserver;

namespace {

const std::string kId = "urn:uuid:0a0b0c0d-1111-2222-3333-444455556666";
std::string match(const std::string& types, const std::string& at) {
    return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"x\"><s:Header><a:From><a:Address>urn:other</a:Address></a:From></s:Header><s:Body><d:ProbeMatches><d:ProbeMatch>"
           "<a:EndpointReference><a:Address>" + kId + "</a:Address></a:EndpointReference><d:Types>" + types + "</d:Types><d:XAddrs>" + at +
           "</d:XAddrs></d:ProbeMatch></d:ProbeMatches></s:Body></s:Envelope>";
}
const std::string kName = "<e><p:Relationship><p:Host><p:Types>pub:Computer</p:Types><pub:Computer>OFFICE-PC/Workgroup:HOME</pub:Computer></p:Host></p:Relationship></e>";

// A socket of this computer's own, at a port that was free.
struct Local {
    int fd, port = 0;
    explicit Local(int type) : fd(::socket(AF_INET, type, 0)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof(a);
        (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), n);
        if (type == SOCK_STREAM) (void)::listen(fd, 4);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
        port = ntohs(a.sin_port);
    }
    ~Local() { ::close(fd); }
    [[nodiscard]] bool ready() const { pollfd p{fd, POLLIN, 0}; return ::poll(&p, 1, 50) > 0; }
};

void u16(std::string& s, unsigned v) { s += static_cast<char>(v >> 8); s += static_cast<char>(v & 255); }
void named(std::string& s, std::initializer_list<std::string> parts) { for (const auto& p : parts) { s += static_cast<char>(p.size()); s += p; } s += '\0'; }
// "Papers' Disk" at nas.local, port 445.
std::string bonjour(const std::string& question, const std::string& label, unsigned port) {
    std::string s = question.substr(0, 2);
    for (const unsigned v : {0x8400u, 0u, 2u, 0u, 0u}) u16(s, v);
    std::string to, srv;
    named(to, {label, "_smb", "_tcp", "local"});
    named(s, {"_smb", "_tcp", "local"});
    for (const unsigned v : {12u, 1u, 0u, 10u, static_cast<unsigned>(to.size())}) u16(s, v);
    s += to + to;
    for (const unsigned v : {0u, 0u, port}) u16(srv, v);
    named(srv, {"nas", "local"});
    for (const unsigned v : {33u, 1u, 0u, 10u, static_cast<unsigned>(srv.size())}) u16(s, v);
    return s + srv;
}

// Answers both searches till it's gone.
struct Computers {
    Local mdns{SOCK_DGRAM}, wsd{SOCK_DGRAM}, web{SOCK_STREAM};
    std::string label = "Papers' Disk", types = "wsdp:Device pub:Computer", name = kName;
    unsigned port = 445;
    std::atomic<bool> stop{false};
    std::atomic<int> asked{0}, named_{0};
    std::thread t;
    Computers() { ::setenv("FBX_NEARBY", (std::to_string(mdns.port) + "," + std::to_string(wsd.port)).c_str(), 1); }
    void run() {
        t = std::thread([this] {
            while (!stop) {
                for (const Local* l : {&mdns, &wsd}) {
                    if (!l->ready()) continue;
                    char b[4096];
                    sockaddr_in from{};
                    socklen_t n = sizeof(from);
                    const ssize_t got = ::recvfrom(l->fd, b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &n);
                    if (got <= 0) continue;
                    ++asked;
                    const std::string q(b, static_cast<size_t>(got));
                    const std::string a = l == &mdns ? bonjour(q, label, port) : match(types, "http://10.9.9.9:1/x http://127.0.0.1:" + std::to_string(web.port) + "/me");
                    (void)::sendto(l->fd, a.data(), a.size(), 0, reinterpret_cast<sockaddr*>(&from), n);
                }
                if (web.ready()) {
                    const int c = ::accept(web.fd, nullptr, nullptr);
                    char b[8192];
                    if (::recv(c, b, sizeof(b), 0) > 0) ++named_;
                    const std::string a = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(name.size()) + "\r\n\r\n" + name;
                    (void)::send(c, a.data(), a.size(), MSG_NOSIGNAL);
                    ::close(c);
                }
            }
        });
    }
    ~Computers() { stop = true; if (t.joinable()) t.join(); ::setenv("FBX_NEARBY", "none", 1); }
};

}  // namespace

TEST(WsDiscovery, ReadsAnAnswer) {
    const auto all = wsd::devices(match("wsdp:Device pub:Computer", "http://192.168.0.7:5357/a-b/  http://[fe80::1]:5357/a-b/"));
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ(kId, all[0].id);
    EXPECT_TRUE(all[0].computer);
    const auto p = wsd::whereToAsk(all[0], "192.168.0.7");
    ASSERT_TRUE(p);
    EXPECT_EQ(5357, p->port);
    EXPECT_EQ("/a-b/", p->path);
    EXPECT_FALSE(wsd::devices(match("wsdp:Device wprt:PrintDeviceType", "")).at(0).computer);
    EXPECT_EQ("OFFICE-PC", wsd::computerName(kName));
    EXPECT_EQ("PC", wsd::computerName("<Computer>PC\\Domain:WORK</Computer>"));
}

TEST(WsDiscovery, IsOnlyEverAskedWhereItAnsweredFrom) {
    const auto d = wsd::devices(match("pub:Computer", "http://10.0.0.1:80/x https://192.168.0.7/y http://192.168.0.7:0/z http://192.168.0.7:99999/z")).at(0);
    const auto p = wsd::whereToAsk(d, "192.168.0.7");               // (none of those: the usual place, there)
    ASSERT_TRUE(p);
    EXPECT_EQ(5357, p->port);
    EXPECT_EQ("/0a0b0c0d-1111-2222-3333-444455556666/", p->path);
    EXPECT_NE(wsd::askName(d, *p, "192.168.0.7", "1", "2").find("\r\nHost: 192.168.0.7:5357\r\n"), std::string::npos);
}

TEST(WsDiscovery, NothingOfAnAnswerCanMeanSomethingInOurQuestion) {
    std::string x = match("pub:Computer", "http://192.168.0.7/a\"b http://192.168.0.7/ok");
    EXPECT_EQ("/ok", wsd::whereToAsk(wsd::devices(x).at(0), "192.168.0.7")->path);
    x.replace(x.find(kId), kId.size(), "urn:&quot;x");
    EXPECT_TRUE(wsd::devices(x).empty());
    EXPECT_TRUE(wsd::elements("<!DOCTYPE a [<!ENTITY b \"c\">]><a>&b;</a>").empty());
}

TEST(WsDiscovery, ReadsAnAnswerInPieces) {
    const std::string head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    EXPECT_EQ("hello you", wsd::bodyOf(head + "5\r\nhello\r\n4;x=y\r\n you\r\n0\r\n\r\n"));
    EXPECT_EQ("hello y", wsd::bodyOf(head + "5\r\nhello\r\n4\r\n y"));
    EXPECT_EQ("", wsd::bodyOf(head + "ffffffffffffffff\r\nx"));
    EXPECT_EQ("", wsd::bodyOf("HTTP/1.1 404 Not Found\r\n\r\n<Computer>X</Computer>"));
}

TEST(WsDiscovery, RubbishDoesNoHarm) {
    std::mt19937 rnd(27);
    const std::string good[] = {match("wsdp:Device pub:Computer", "http://192.168.0.7:5357/a/"), kName, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"};
    for (int i = 0; i < 30000; ++i) {
        std::string s = good[rnd() % 3];
        for (unsigned k = rnd() % 6 + 1; k > 0 && !s.empty(); --k) {
            const size_t at = rnd() % s.size();
            switch (rnd() % 4) {
                case 0: s[at] = static_cast<char>(rnd()); break;
                case 1: s.erase(at, rnd() % 40); break;
                case 2: s.insert(at, s.substr(rnd() % s.size(), rnd() % 40)); break;
                default: s.resize(at); break;
            }
        }
        for (const auto& d : wsd::devices(s)) if (const auto p = wsd::whereToAsk(d, "192.168.0.7")) EXPECT_TRUE(wsd::plainAddress(p->path));
        (void)wsd::computerName(s);
        (void)wsd::bodyOf(s);
        EXPECT_TRUE(nearby::cleaned(s).size() <= 240);
    }
}

TEST(Nearby, NamesAreCleaned) {
    EXPECT_EQ("Papers' Disk", nearby::cleaned("  Papers'\n   Disk "));
    EXPECT_EQ("한글 디스크", nearby::cleaned("한글 디스크"));
    EXPECT_EQ("abc", nearby::cleaned("a\xE2\x80\xAE" "b\xEF\x80\x81" "c\x07\xFF\xC0\x80"));   // turned round, a sign, a bell, broken
    EXPECT_EQ(60u, nearby::cleaned(std::string(500, 'x')).size());
    EXPECT_EQ("", nearby::cleaned("\xE2\x80\x8B"));
}

TEST(Nearby, TheSameName) {
    EXPECT_TRUE(nearby::sameName("NAS", "nas.local"));
    EXPECT_TRUE(nearby::sameName("nas.local.", "Nas.LOCAL"));
    EXPECT_FALSE(nearby::sameName("nas", "nas2"));
    EXPECT_FALSE(nearby::sameName("", ".local"));
    for (const char* good : {"192.168.0.7", "0.0.0.0", "255.255.255.255"}) EXPECT_TRUE(shares::goodAddress(good)) << good;
    for (const char* bad : {"", "1.2.3", "1.2.3.4.5", "1.2.3.256", "01.2.3.4", "1.2.3.4 ", "1..2.3", "nas"}) EXPECT_FALSE(shares::goodAddress(bad)) << bad;
}

TEST(Nearby, FindsThemBothWays) {
    Computers c;
    c.run();
    std::vector<nearby::Found> mac, windows;
    std::thread t([&] { mac = nearby::look(nearby::Way::Bonjour); });
    windows = nearby::look(nearby::Way::Windows);
    t.join();
    ASSERT_EQ(1u, mac.size());
    EXPECT_EQ("Papers' Disk", mac[0].shown);
    EXPECT_EQ("nas.local", mac[0].computer);
    EXPECT_EQ("127.0.0.1", mac[0].address);
    ASSERT_EQ(1u, windows.size());
    EXPECT_EQ("OFFICE-PC", windows[0].shown);
    EXPECT_EQ("OFFICE-PC", windows[0].computer);
    EXPECT_EQ(4, c.asked) << "each is asked twice, and no more";
    EXPECT_EQ(1, c.named_) << "its name is asked for once";
}

TEST(Nearby, NoNamesFromOutside) {
    for (const char* good : {"nas.local", "NAS.Local", "OFFICE-PC", "disk_2", "2nd"}) EXPECT_TRUE(nearby::nameOfHere(good)) << good;
    for (const char* bad : {"evil.example.com", "8.8.8.8", "16909060", "0x1020304", ".local", "a.local.example.com", "a b", ""}) EXPECT_FALSE(nearby::nameOfHere(bad)) << bad;
    EXPECT_EQ("", nearby::cleaned("\u3164\u00A0\u3000\u115F"));
    Computers c;
    c.name = "<Computer>evil.example.com/Workgroup:X</Computer>";
    c.run();
    const auto all = nearby::look(nearby::Way::Windows);
    ASSERT_EQ(1u, all.size());
    EXPECT_EQ("127.0.0.1", all[0].computer);
}

TEST(Nearby, WhereItsExpectedItsFoundAtOnce) {
    Computers c;
    c.run();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ("127.0.0.1", nearby::addressOf("NAS", "127.0.0.1"));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1700));
    EXPECT_EQ("", nearby::addressOf("other", "127.0.0.1"));
}

TEST(Nearby, OnlyOneOfThatNameIsIt) {
    Computers c;
    c.run();
    EXPECT_EQ("127.0.0.1", nearby::addressOf("office-pc"));
}

TEST(Nearby, NotAPrinterNorOneSharedElsewhere) {
    Computers c;
    c.types = "wsdp:Device wprt:PrintDeviceType";
    c.port = 4455;
    c.run();
    std::vector<nearby::Found> mac;
    std::thread t([&] { mac = nearby::look(nearby::Way::Bonjour); });
    EXPECT_TRUE(nearby::look(nearby::Way::Windows).empty());
    t.join();
    EXPECT_TRUE(mac.empty());
    EXPECT_EQ(0, c.named_);
}
