// The answering half of mDNS (mdns_answer.h), read back with the asking half (mdns_parse.h),
// and xannounce itself on 127.0.0.1, by mDNS and by WS-Discovery as Windows asks. (XANNOUNCE
// names the built program; without it, skipped.)
#include "xserver/mdns_answer.h"
#include "xserver/wsd_answer.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

using namespace fbx::xserver;

namespace {

mdns::Me anna() {
    mdns::Me m;
    m.instance = "OSX";
    m.host = "osx";
    m.port = 445;
    m.v4 = {{192, 168, 0, 9}};
    m.v6 = {{0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9}};
    return m;
}

std::vector<uint8_t> ask(std::vector<std::string> names, uint16_t type, uint16_t id = 0) {
    auto q = mdns::buildQuery(names, id);
    // (buildQuery asks for PTR: the type of each question changed in place)
    size_t at = 12;
    for (size_t i = 0; i < names.size(); ++i) {
        while (q[at] != 0) at += 1 + q[at];
        q[at + 1] = static_cast<uint8_t>(type >> 8);
        q[at + 2] = static_cast<uint8_t>(type & 0xFF);
        at += 5;
    }
    return q;
}

std::vector<mdns::Record> said(const std::vector<uint8_t>& p) { return mdns::parseResponse(p.data(), p.size()); }

size_t count(const std::vector<mdns::Record>& rs, uint16_t type) {
    return static_cast<size_t>(std::count_if(rs.begin(), rs.end(), [&](const mdns::Record& r) { return r.type == type; }));
}

}  // namespace

TEST(MdnsAnswer, TheServiceIsFound) {
    const auto q = ask({"_smb._tcp.local"}, mdns::kTypePtr);
    const auto parsed = mdns::parseQuery(q.data(), q.size());
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed->questions.size(), 1u);
    const auto pkt = mdns::answer(anna(), *parsed, false);
    const auto rs = said(pkt);
    // What our own Files reads of it (nearby.cc): the instance, its host, port and address.
    const auto found = mdns::instances(rs, {"_smb._tcp.local"});
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].label, "OSX");
    EXPECT_EQ(found[0].host, "osx.local");
    EXPECT_EQ(found[0].port, 445);
    EXPECT_EQ(found[0].address, "192.168.0.9");
    EXPECT_EQ(count(rs, mdns::kTypeAaaa), 1u);
    EXPECT_EQ(count(rs, mdns::kTypeTxt), 1u);
    EXPECT_EQ(pkt[0], 0);   // (multicast: id 0, no questions)
    EXPECT_EQ(pkt[5], 0);
}

TEST(MdnsAnswer, EachNameAnswersForItself) {
    const mdns::Me m = anna();
    const auto of = [&](std::string name, uint16_t type) {
        const auto q = ask({name}, type);
        return said(mdns::answer(m, *mdns::parseQuery(q.data(), q.size()), false));
    };
    auto rs = of("OSX.local", mdns::kTypeA);                              // (names: any case)
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].address, "192.168.0.9");
    EXPECT_EQ(rs[0].ttl, mdns::kHostTtl);
    EXPECT_EQ(of("osx.local", mdns::kTypeAaaa).size(), 1u);
    EXPECT_EQ(count(of("osx.local", mdns::kTypeAny), mdns::kTypeA), 1u);
    rs = of("OSX._smb._tcp.local", mdns::kTypeSrv);
    ASSERT_GE(rs.size(), 1u);
    EXPECT_EQ(rs[0].type, mdns::kTypeSrv);
    EXPECT_EQ(rs[0].target, "osx.local");
    EXPECT_EQ(count(rs, mdns::kTypeA), 1u);                             // (the address, besides)
    rs = of("_services._dns-sd._udp.local", mdns::kTypePtr);
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].target, "_smb._tcp.local");
    // Not ours: nothing said.
    EXPECT_TRUE(of("_ipp._tcp.local", mdns::kTypePtr).empty());
    EXPECT_TRUE(of("other.local", mdns::kTypeA).empty());
    EXPECT_TRUE(of("OSX._smb._tcp.local", mdns::kTypeA).empty());
    mdns::Me no6 = m;
    no6.v6.clear();
    const auto q = ask({"osx.local"}, mdns::kTypeAaaa);
    EXPECT_TRUE(mdns::answer(no6, *mdns::parseQuery(q.data(), q.size()), false).empty());
}

TEST(MdnsAnswer, ALegacyQuestionGetsItsOwn) {
    // From a port other than 5353 (our own Files asks so, RFC 6762 §6.7): its id and
    // questions back, short TTLs, no cache-flush bit.
    const auto q = ask({"_smb._tcp.local"}, mdns::kTypePtr, 0x4242);
    const auto pkt = mdns::answer(anna(), *mdns::parseQuery(q.data(), q.size()), true);
    ASSERT_GT(pkt.size(), 12u);
    EXPECT_EQ(pkt[0], 0x42);
    EXPECT_EQ(pkt[1], 0x42);
    EXPECT_EQ(pkt[5], 1);   // the question
    const auto rs = said(pkt);
    ASSERT_FALSE(rs.empty());
    for (const auto& r : rs) EXPECT_LE(r.ttl, mdns::kLegacyTtl) << r.name;
    EXPECT_EQ(mdns::instances(rs, {"_smb._tcp.local"}).size(), 1u);
}

TEST(MdnsAnswer, AnnouncedAndForgotten) {
    const auto hello = said(mdns::announcement(anna()));
    EXPECT_EQ(count(hello, mdns::kTypePtr), 2u);   // (the types there are, and ours)
    EXPECT_EQ(count(hello, mdns::kTypeSrv), 1u);
    EXPECT_EQ(count(hello, mdns::kTypeA), 1u);
    EXPECT_EQ(mdns::instances(hello, {"_smb._tcp.local"}).size(), 1u);
    for (const auto& r : said(mdns::announcement(anna(), true))) EXPECT_EQ(r.ttl, 0u) << r.name;
}

TEST(MdnsAnswer, WhatIsntAQuestion) {
    EXPECT_FALSE(mdns::parseQuery(nullptr, 0));
    const auto resp = mdns::announcement(anna());
    EXPECT_FALSE(mdns::parseQuery(resp.data(), resp.size()));            // a response
    auto q = ask({"_smb._tcp.local"}, mdns::kTypePtr);
    for (size_t cut = 0; cut < q.size(); ++cut) EXPECT_FALSE(mdns::parseQuery(q.data(), cut)) << cut;
    q[2] = 0x28;                                                         // another opcode
    EXPECT_FALSE(mdns::parseQuery(q.data(), q.size()));
    std::vector<uint8_t> loop = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 12, 0, 12, 0, 1};
    EXPECT_FALSE(mdns::parseQuery(loop.data(), loop.size()));            // a name pointing at itself
    // Random bytes never crash it (nor give an answer of nothing asked).
    uint32_t x = 12345;
    for (int i = 0; i < 20000; ++i) {
        std::vector<uint8_t> b(12 + (i % 80));
        for (auto& c : b) { x = x * 1103515245 + 12345; c = static_cast<uint8_t>(x >> 16); }
        b[2] &= 0x07;
        if (auto p = mdns::parseQuery(b.data(), b.size())) (void)mdns::answer(anna(), *p, (i & 1) != 0);
    }
}

TEST(MdnsAnswer, NamesFitForTheNetwork) {
    EXPECT_EQ(mdns::hostLabel("OSX.example.org"), "osx");
    EXPECT_EQ(mdns::hostLabel("my_laptop!"), "mylaptop");
    EXPECT_EQ(mdns::hostLabel(""), "freebsdx");
}

namespace {
uint16_t freePort(int type) {
    uint16_t port = 0;
    {
        const int s = ::socket(AF_INET, type, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { ::close(s); return 0; }
        socklen_t l = sizeof a;
        ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &l);
        port = ntohs(a.sin_port);
        ::close(s);
    }
    return port;
}
}  // namespace

TEST(MdnsAnswer, XannounceAnswers) {
    const char* prog = std::getenv("XANNOUNCE");
    if (!prog) GTEST_SKIP() << "XANNOUNCE not set";
    const uint16_t port = freePort(SOCK_DGRAM), wport = freePort(SOCK_DGRAM), hport = freePort(SOCK_STREAM), lport = freePort(SOCK_DGRAM);
    ASSERT_TRUE(port && wport && hport && lport);
    const std::string ps = std::to_string(port), ws = std::to_string(wport), hs = std::to_string(hport), ls = std::to_string(lport);
    const char* argv[] = {prog, "--name", "OSX", "--host", "osx", "--port", "14450", "--mdns-port", ps.c_str(),
                          "--wsd-port", ws.c_str(), "--http-port", hs.c_str(), "--llmnr-port", ls.c_str(), "--loopback", nullptr};
    pid_t pid = 0;
    ASSERT_EQ(::posix_spawn(&pid, prog, nullptr, nullptr, const_cast<char**>(argv), environ), 0);
    const int c = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto q = mdns::buildQuery({"_smb._tcp.local"}, 7);
    std::vector<mdns::Instance> found;
    for (int i = 0; i < 40 && found.empty(); ++i) {   // (until it's up)
        ::sendto(c, q.data(), q.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
        pollfd p{c, POLLIN, 0};
        if (::poll(&p, 1, 100) == 1) {
            uint8_t buf[2048];
            const ssize_t n = ::recv(c, buf, sizeof buf, 0);
            if (n > 0) found = mdns::instances(mdns::parseResponse(buf, static_cast<size_t>(n)), {"_smb._tcp.local"});
        }
    }
    ::close(c);

    // Windows' way: a Probe, then its name over HTTP from where the answer says.
    const int u = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in wto = to;
    wto.sin_port = htons(wport);
    const std::string probe = wsd::probe("11111111-2222-4333-8444-555555555555");
    std::vector<wsd::Device> devices;
    for (int i = 0; i < 20 && devices.empty(); ++i) {
        ::sendto(u, probe.data(), probe.size(), 0, reinterpret_cast<sockaddr*>(&wto), sizeof wto);
        pollfd p{u, POLLIN, 0};
        if (::poll(&p, 1, 100) == 1) {
            char buf[8192];
            const ssize_t n = ::recv(u, buf, sizeof buf, 0);
            if (n > 0) devices = wsd::devices({buf, static_cast<size_t>(n)});
        }
    }
    ::close(u);
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_TRUE(devices[0].computer);
    const auto place = wsd::whereToAsk(devices[0], "127.0.0.1");
    ASSERT_TRUE(place);
    EXPECT_EQ(place->port, hport);
    const int h = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in hto = to;
    hto.sin_port = htons(hport);
    ASSERT_EQ(::connect(h, reinterpret_cast<sockaddr*>(&hto), sizeof hto), 0);
    const std::string get = wsd::askName(devices[0], *place, "127.0.0.1", "bbbbbbbb-0000-4000-8000-000000000002", "cccccccc-0000-4000-8000-000000000003");
    ASSERT_EQ(::send(h, get.data(), get.size(), 0), static_cast<ssize_t>(get.size()));
    std::string answer;
    char buf[4096];
    for (ssize_t n; (n = ::recv(h, buf, sizeof buf, 0)) > 0;) answer.append(buf, static_cast<size_t>(n));
    ::close(h);
    EXPECT_EQ(wsd::computerName(wsd::bodyOf(answer)), "OSX");
    // A slow one is let go (and the program goes on answering).
    const int slow = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(::connect(slow, reinterpret_cast<sockaddr*>(&hto), sizeof hto), 0);
    ::send(slow, "POST /", 6, 0);
    pollfd sp{slow, POLLIN, 0};
    EXPECT_EQ(::poll(&sp, 1, 5000), 1);
    EXPECT_EQ(::recv(slow, buf, sizeof buf, 0), 0);
    ::close(slow);

    // LLMNR: by its bare name, as Windows asks for \\OSX\.
    {
        const int l = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in lto = to;
        lto.sin_port = htons(lport);
        const uint8_t q[] = {0xAB, 0xCD, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 3, 'o', 's', 'x', 0, 0, 1, 0, 1};
        ::sendto(l, q, sizeof q, 0, reinterpret_cast<sockaddr*>(&lto), sizeof lto);
        pollfd lp{l, POLLIN, 0};
        ASSERT_EQ(::poll(&lp, 1, 2000), 1);
        uint8_t buf2[512];
        const ssize_t n = ::recv(l, buf2, sizeof buf2, 0);
        ::close(l);
        ASSERT_GT(n, 12);
        EXPECT_EQ(buf2[0], 0xAB);
        const auto rs = mdns::parseResponse(buf2, static_cast<size_t>(n));
        ASSERT_EQ(rs.size(), 1u);
        EXPECT_EQ(rs[0].address, "127.0.0.1");
    }

    ::kill(pid, SIGTERM);
    int st = 0;
    ::waitpid(pid, &st, 0);
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].label, "OSX");
    EXPECT_EQ(found[0].port, 14450);
    EXPECT_EQ(found[0].address, "127.0.0.1");
    EXPECT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0) << st;
}

TEST(MdnsAnswer, IsTheNameTaken) {
    const mdns::Me m = anna();
    // The probe: two questions asking for a direct answer, what we'd say in the authority section.
    const auto pkt = mdns::probe(m);
    const auto q = mdns::parseQuery(pkt.data(), pkt.size());
    ASSERT_TRUE(q);
    ASSERT_EQ(q->questions.size(), 2u);
    EXPECT_EQ(q->questions[0].name, "osx.local");
    EXPECT_TRUE(q->questions[0].unicast);
    EXPECT_EQ(q->questions[1].name, "OSX._smb._tcp.local");
    EXPECT_EQ(pkt[9], 3);   // (SRV, A, AAAA in the authority section)
    // Another's answer for our name: taken. Our own come back, or a goodbye: not.
    mdns::Me other = m;
    other.v4 = {{192, 168, 0, 77}};
    EXPECT_TRUE(mdns::taken(m, said(mdns::announcement(other))));
    EXPECT_FALSE(mdns::taken(m, said(mdns::announcement(m))));
    EXPECT_FALSE(mdns::taken(m, said(mdns::announcement(other, true))));
    mdns::Me elsewhere = m;                 // (our instance's name on another host)
    elsewhere.host = "printer";
    elsewhere.v4 = {{192, 168, 0, 78}};
    EXPECT_TRUE(mdns::taken(m, said(mdns::announcement(elsewhere))));
    mdns::Me unrelated = elsewhere;         // (someone else, by other names)
    unrelated.instance = "NAS";
    EXPECT_FALSE(mdns::taken(m, said(mdns::announcement(unrelated))));
    // The next names to try.
    const auto two = mdns::renamed(m, "OSX", "osx", 2);
    EXPECT_EQ(two.instance, "OSX (2)");
    EXPECT_EQ(two.host, "osx-2");
    EXPECT_FALSE(mdns::taken(two, said(mdns::announcement(other))));   // (osx.local is another's; osx-2 is free)
    const auto long_one = mdns::renamed(m, std::string(63, 'A'), std::string(63, 'a'), 12);
    EXPECT_LE(long_one.instance.size(), 63u);
    EXPECT_LE(long_one.host.size(), 63u);
}

TEST(MdnsAnswer, TwoProbingAtOnce) {
    const mdns::Me m = anna();
    mdns::Me higher = m, lower = m;
    higher.v4 = {{192, 168, 0, 200}};
    lower.v4 = {{192, 168, 0, 2}};
    const auto theirs = [](const mdns::Me& o) {
        const auto p = mdns::probe(o);
        return mdns::claimsIn(p.data(), p.size(), "osx.local");
    };
    const auto ours = mdns::ourClaims(m, "osx.local");
    ASSERT_EQ(ours.size(), 2u);                                   // (A and AAAA)
    EXPECT_TRUE(mdns::weLose(ours, theirs(higher)));               // (they're the greater: we wait)
    EXPECT_FALSE(mdns::weLose(ours, theirs(lower)));
    EXPECT_FALSE(mdns::weLose(ours, theirs(m)));                   // (ourselves, come back: nothing)
    EXPECT_FALSE(mdns::weLose(ours, mdns::ourClaims(m, "other.local")));
    // A response or a plain question has no claims.
    const auto a = mdns::announcement(higher);
    EXPECT_TRUE(mdns::claimsIn(a.data(), a.size(), "osx.local").empty());
    const auto q = mdns::buildQuery({"osx.local"});
    EXPECT_TRUE(mdns::claimsIn(q.data(), q.size(), "osx.local").empty());
    for (size_t cut = 0; cut < a.size(); ++cut) (void)mdns::claimsIn(a.data(), cut, "osx.local");
}

TEST(MdnsAnswer, ByItsBareName) {
    // LLMNR: Windows asks "OSX" (no .local) when \\OSX\ is typed.
    const mdns::Me m = anna();
    const auto ask = [](std::string name, uint16_t type, uint16_t id) {
        std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF), 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
        q.push_back(static_cast<uint8_t>(name.size()));
        q.insert(q.end(), name.begin(), name.end());
        q.insert(q.end(), {0, static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type & 0xFF), 0, 1});
        return q;
    };
    const std::vector<std::string> names = {"OSX", "osx"};
    auto q = ask("osx", mdns::kTypeA, 0x1234);
    auto a = mdns::llmnrAnswer(m, names, q.data(), q.size());
    ASSERT_GT(a.size(), 12u);
    EXPECT_EQ(a[0], 0x12);
    EXPECT_EQ(a[1], 0x34);
    EXPECT_EQ(a[2] & 0x80, 0x80);
    const auto rs = said(a);
    ASSERT_EQ(rs.size(), 1u);
    EXPECT_EQ(rs[0].address, "192.168.0.9");
    EXPECT_EQ(rs[0].ttl, mdns::kLlmnrTtl);
    q = ask("OSX", mdns::kTypeAaaa, 1);
    EXPECT_EQ(count(said(mdns::llmnrAnswer(m, names, q.data(), q.size())), mdns::kTypeAaaa), 1u);
    mdns::Me no6 = m;
    no6.v6.clear();
    a = mdns::llmnrAnswer(no6, names, q.data(), q.size());
    ASSERT_FALSE(a.empty());                       // (ours, with nothing of that type)
    EXPECT_TRUE(said(a).empty());
    q = ask("printer", mdns::kTypeA, 2);
    EXPECT_TRUE(mdns::llmnrAnswer(m, names, q.data(), q.size()).empty());
    q = ask("osx", mdns::kTypeA, 3);
    q[2] = 0x80;                                   // (a response isn't asked)
    EXPECT_TRUE(mdns::llmnrAnswer(m, names, q.data(), q.size()).empty());
    q = ask("osx", mdns::kTypeA, 4);
    for (size_t cut = 0; cut < q.size(); ++cut) EXPECT_TRUE(mdns::llmnrAnswer(m, names, q.data(), cut).empty()) << cut;
}
