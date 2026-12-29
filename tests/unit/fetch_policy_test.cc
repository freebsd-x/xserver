// Unit tests for fetch_policy.h — which hosts each app may reach through
// com.freebsdx.Fetch, and the URL parsing that decides it.

#include "xserver/fetch_policy.h"
#include "xserver/told_url.h"

#include <gtest/gtest.h>

namespace fp = fbx::xserver::fetch_policy;

TEST(FetchPolicy, MapsReachesItsHosts) {
    EXPECT_TRUE(fp::allowed("com.freebsdx.maps", "https://tile.openstreetmap.org/12/2076/1410.png"));
    EXPECT_TRUE(fp::allowed("com.freebsdx.maps",
                            "https://nominatim.openstreetmap.org/search?q=Paris&format=json&limit=1"));
    EXPECT_TRUE(fp::allowed("com.freebsdx.maps", "http://ip-api.com/json"));
    EXPECT_TRUE(fp::allowed("com.freebsdx.maps", "HTTPS://TILE.OpenStreetMap.org/1/0/0.png"));
}

TEST(FetchPolicy, OtherAppsAndUnknownCallersAreRefused) {
    EXPECT_FALSE(fp::allowed("com.freebsdx.weather", "https://tile.openstreetmap.org/1/0/0.png"));
    EXPECT_FALSE(fp::allowed("", "https://tile.openstreetmap.org/1/0/0.png"));
}

TEST(FetchPolicy, OnlyTheExactHost) {
    const char* app = "com.freebsdx.maps";
    EXPECT_FALSE(fp::allowed(app, "https://example.com/"));
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org.evil.example/1/0/0.png"));
    EXPECT_FALSE(fp::allowed(app, "https://evil.example/tile.openstreetmap.org/1/0/0.png"));
    EXPECT_FALSE(fp::allowed(app, "https://x.tile.openstreetmap.org/1/0/0.png"));
}

TEST(FetchPolicy, NoUserinfoPortsOrOddCharacters) {
    const char* app = "com.freebsdx.maps";
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org@evil.example/"));
    EXPECT_FALSE(fp::allowed(app, "https://evil.example@tile.openstreetmap.org/"));
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org:8443/1/0/0.png"));
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org/a b"));
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org\\@evil.example/"));
    EXPECT_FALSE(fp::allowed(app, "https://tile.openstreetmap.org/\n"));
    EXPECT_FALSE(fp::allowed(app, "https://[::1]/"));
}

TEST(FetchPolicy, SchemeRules) {
    const char* app = "com.freebsdx.maps";
    EXPECT_FALSE(fp::allowed(app, "http://tile.openstreetmap.org/1/0/0.png"));   // https only
    EXPECT_FALSE(fp::allowed(app, "file:///etc/passwd"));
    EXPECT_FALSE(fp::allowed(app, "ftp://tile.openstreetmap.org/"));
    EXPECT_FALSE(fp::allowed(app, "tile.openstreetmap.org/1/0/0.png"));
    EXPECT_FALSE(fp::allowed(app, std::string("https://tile.openstreetmap.org/") + std::string(300, 'a')));
}

TEST(FetchPolicy, KnownHostAndCacheability) {
    bool cacheable = false;
    EXPECT_TRUE(fp::knownHost("https://tile.openstreetmap.org/1/0/0.png", &cacheable));
    EXPECT_TRUE(cacheable);
    EXPECT_TRUE(fp::knownHost("https://nominatim.openstreetmap.org/search?q=x", &cacheable));
    EXPECT_FALSE(cacheable);   // search results are never cached
    EXPECT_FALSE(fp::knownHost("https://example.com/"));
}

TEST(FetchPolicy, CompositorServicesHaveTheirOwnHosts) {
    const auto comp = fp::kCompositor;
    EXPECT_TRUE(fp::allowed(comp, "https://wttr.in/Paris?format=j1"));
    EXPECT_TRUE(fp::allowed(comp, "https://pkg.freebsd-x.org/catalog.json"));
    EXPECT_TRUE(fp::allowed(comp, "https://raw.githubusercontent.com/StevenBlack/hosts/master/hosts"));
    // Packages may not come from just anywhere any more.
    EXPECT_FALSE(fp::allowed(comp, "https://evil.example/app.xpkg"));
    EXPECT_FALSE(fp::allowed(comp, "http://pkg.freebsd-x.org/catalog.json"));   // https only
    // ...and an app can't reach the compositor's hosts.
    EXPECT_FALSE(fp::allowed("com.freebsdx.maps", "https://wttr.in/Paris"));
    EXPECT_FALSE(fp::allowed("com.freebsdx.maps", "https://pkg.freebsd-x.org/x.xpkg"));
}

TEST(FetchPolicy, SizeLimitsFollowTheRule) {
    size_t limit = 0;
    bool cacheable = true;
    ASSERT_TRUE(fp::knownHost("https://pkg.freebsd-x.org/big.xpkg", &cacheable, &limit));
    EXPECT_EQ(limit, 256 * fp::kMiB);   // packages are large
    EXPECT_FALSE(cacheable);
    ASSERT_TRUE(fp::knownHost("https://tile.openstreetmap.org/1/0/0.png", &cacheable, &limit));
    EXPECT_EQ(limit, 8 * fp::kMiB);
    EXPECT_TRUE(cacheable);
}

namespace {
bool privateV4(const char* text) {
    struct sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, text, &a.sin_addr);
    return fbx::xserver::fetch_policy::isPrivateAddress(reinterpret_cast<const struct sockaddr*>(&a));
}
bool privateV6(const char* text) {
    struct sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    inet_pton(AF_INET6, text, &a.sin6_addr);
    return fbx::xserver::fetch_policy::isPrivateAddress(reinterpret_cast<const struct sockaddr*>(&a));
}
}  // namespace

TEST(WebPolicy, UrlsABrowserMayAskFor) {
    using fbx::xserver::fetch_policy::webUrlAllowed;
    EXPECT_TRUE(webUrlAllowed("https://example.com/"));
    EXPECT_TRUE(webUrlAllowed("HTTP://example.com"));
    EXPECT_TRUE(webUrlAllowed("https://example.com:8443/a?b=c#d"));
    EXPECT_TRUE(webUrlAllowed("http://example.com:80/"));
    EXPECT_TRUE(webUrlAllowed("https://example.com/?q=" + std::string(20000, 'a')));   // (some pages' own are that long)
    EXPECT_FALSE(webUrlAllowed("https://example.com/?q=" + std::string(fbx::xserver::fetch_policy::kWebMaxUrl, 'a')));
    EXPECT_FALSE(webUrlAllowed("file:///etc/passwd"));
    EXPECT_FALSE(webUrlAllowed("ftp://example.com/"));
    EXPECT_FALSE(webUrlAllowed("javascript:alert(1)"));
    EXPECT_FALSE(webUrlAllowed("https://user:pw@example.com/"));
    EXPECT_FALSE(webUrlAllowed("https://example.com@evil.test/"));
    EXPECT_FALSE(webUrlAllowed("http://example.com:25/"));     // not the web's ports
    EXPECT_FALSE(webUrlAllowed("http://example.com:22/"));
    EXPECT_FALSE(webUrlAllowed("http://example.com:99999/"));
    EXPECT_FALSE(webUrlAllowed("http://example.com:x/"));
    EXPECT_FALSE(webUrlAllowed("http://[::1]/"));
    EXPECT_FALSE(webUrlAllowed("http:///nohost"));
    EXPECT_FALSE(webUrlAllowed("http://a b/"));
    EXPECT_FALSE(webUrlAllowed("http://a\\b/"));
    EXPECT_TRUE(webUrlAllowed("https://example.com/" + std::string(1000, 'a')));
    EXPECT_FALSE(webUrlAllowed("https://example.com/" + std::string(9000, 'a')));
}

TEST(WebPolicy, ReachingForTheLocalNetworkIsRefused) {
    for (const char* a : {"127.0.0.1", "127.1.2.3", "10.0.0.1", "192.168.0.1", "172.16.0.1", "172.31.255.255", "169.254.169.254",
                          "0.0.0.0", "100.64.0.1", "224.0.0.1", "255.255.255.255"})
        EXPECT_TRUE(privateV4(a)) << a;
    for (const char* a : {"1.1.1.1", "8.8.8.8", "172.32.0.1", "172.15.0.1", "192.167.0.1", "100.128.0.1", "93.184.216.34"})
        EXPECT_FALSE(privateV4(a)) << a;
    for (const char* a : {"::1", "::", "fe80::1", "fc00::1", "fd12::1", "ff02::1", "::ffff:127.0.0.1", "::ffff:192.168.1.1"})
        EXPECT_TRUE(privateV6(a)) << a;
    for (const char* a : {"2001:4860:4860::8888", "::ffff:8.8.8.8"}) EXPECT_FALSE(privateV6(a)) << a;
}

TEST(WebPolicy, OtherAppsKeepTheirAllowlists) {
    using namespace fbx::xserver::fetch_policy;
    EXPECT_FALSE(allowed("com.freebsdx.maps", "https://example.com/"));
    EXPECT_FALSE(allowed(kWebApp, "https://example.com/"));   // only the web flag's path, which checks who asks
    EXPECT_FALSE(knownHost("https://example.com/"));
}

TEST(WebPolicy, ScriptRequestsCarryOnlyWhatAPageMaySet) {
    using namespace fbx::xserver::fetch_policy;
    for (const char* m : {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"}) EXPECT_TRUE(scriptMethodAllowed(m)) << m;
    for (const char* m : {"CONNECT", "TRACE", "TRACK", "get", "", "GET\n"}) EXPECT_FALSE(scriptMethodAllowed(m)) << m;
    EXPECT_TRUE(scriptHeaderAllowed("X-Token", "abc"));
    EXPECT_TRUE(scriptHeaderAllowed("Content-Type", "application/json"));
    EXPECT_TRUE(scriptHeaderAllowed("Origin", "https://example.org"));   // the engine sets it
    for (const char* h : {"Host", "Cookie", "content-length", "Connection", "Transfer-Encoding", "Sec-Fetch-Mode", "Proxy-Authorization", "Set-Cookie"})
        EXPECT_FALSE(scriptHeaderAllowed(h, "x")) << h;
    EXPECT_FALSE(scriptHeaderAllowed("X-Bad", "a\r\nInjected: 1"));
    EXPECT_FALSE(scriptHeaderAllowed("Bad Name", "x"));
    EXPECT_FALSE(scriptHeaderAllowed("", "x"));
    EXPECT_TRUE(formContentTypeAllowed("application/json; charset=utf-8"));
    EXPECT_FALSE(formContentTypeAllowed("not a type"));
}

// The site cookies are kept for: our engine's rule (sdk/xweb url_test's cases), which
// decides what asks for cookies. A difference would take a page's own cookies away.
TEST(WebPolicy, SitesAreOurEnginesSites) {
    using fbx::xserver::fetch_policy::registrableDomain;
    using fbx::xserver::fetch_policy::webSite;
    EXPECT_EQ(webSite("https://www.example.com/a"), webSite("https://img.example.com/b.png"));
    EXPECT_EQ(webSite("http://example.com/"), webSite("https://cdn.example.com:8443/x"));
    EXPECT_NE(webSite("https://example.com/"), webSite("https://example.org/"));
    EXPECT_EQ(webSite("https://www.naver.co.kr/"), "naver.co.kr");
    EXPECT_EQ(webSite("https://news.naver.co.kr/?q"), "naver.co.kr");
    EXPECT_NE(webSite("https://a.co.kr/"), webSite("https://b.co.kr/"));
    EXPECT_EQ(webSite("https://alice.github.io/x"), "alice.github.io");
    EXPECT_NE(webSite("https://alice.github.io/"), webSite("https://bob.github.io/"));
    EXPECT_EQ(webSite("http://127.0.0.1:8000/"), webSite("http://127.0.0.1:9000/x"));
    EXPECT_NE(webSite("http://127.0.0.1/"), webSite("http://localhost/"));
    EXPECT_EQ(webSite("file:///a.html"), "");
    EXPECT_EQ(webSite("data:text/plain,x"), "");
    EXPECT_EQ(webSite("HTTPS://Mail.Google.COM/mail#inbox"), "google.com");
    EXPECT_EQ(registrableDomain("WWW.Example.COM."), "example.com");
    EXPECT_EQ(registrableDomain("bbc.co.uk"), "bbc.co.uk");
    EXPECT_EQ(registrableDomain("www.bbc.co.uk"), "bbc.co.uk");
    EXPECT_EQ(registrableDomain("a.b.c.d.example.com"), "example.com");
    EXPECT_EQ(registrableDomain("localhost"), "localhost");
    EXPECT_EQ(registrableDomain(".a.b"), "a.b");
}

// ── Apps from outside: the hosts a manifest names ─────────────────────────────
TEST(FetchPolicyAppHosts, OnlyFullPublicNames) {
    for (const char* ok : {"api.example.com", "example.org", "a-b.example.co.kr", "xn--3e0b707e.example"}) EXPECT_TRUE(fp::hostNameAllowed(ok)) << ok;
    for (const char* no : {"", "localhost", "printer", "nas.local", "router.lan", "db.internal", "127.0.0.1", "10.0.0.1", "1.1", "*.example.com",
                           "Example.com", "a..b.com", ".example.com", "example.com.", "-a.com", "a-.com", "a.com/x", "a.com:80", "u@a.com", "a b.com", "a.com\n"})
        EXPECT_FALSE(fp::hostNameAllowed(no)) << no;
}

TEST(FetchPolicyAppHosts, TheWholeListOrNone) {
    EXPECT_EQ(fp::appHosts({"a.example.com", "b.example.com"}), "a.example.com\nb.example.com");
    EXPECT_EQ(fp::appHosts({}), "");
    EXPECT_EQ(fp::appHosts({"a.example.com", "localhost"}), "");
    EXPECT_EQ(fp::appHosts({"a.com", "b.com", "c.com", "d.com", "e.com"}), "");          // more than the card has rows for
    const std::string big = std::string(55, 'a') + ".com";
    EXPECT_EQ(fp::appHosts({big, big, big}), "");                                        // longer than it can carry
}

TEST(FetchPolicyAppHosts, ExactHostsOverHttps) {
    const std::string hosts = "api.example.com\nimg.example.com";
    EXPECT_TRUE(fp::namedHost(hosts, "https://api.example.com/v1?q=1"));
    EXPECT_TRUE(fp::namedHost(hosts, "https://IMG.example.com/"));
    for (const char* no : {"http://api.example.com/", "https://example.com/", "https://x.api.example.com/", "https://api.example.com.evil.com/",
                           "https://api.example.com@evil.com/", "https://api.example.com:8443/", "file:///etc/passwd"})
        EXPECT_FALSE(fp::namedHost(hosts, no)) << no;
    EXPECT_FALSE(fp::namedHost("", "https://api.example.com/"));
}

TEST(FetchPolicyAppHosts, ANewHostIsntCovered) {
    EXPECT_TRUE(fp::hasHosts("a.com\nb.com", "b.com"));
    EXPECT_TRUE(fp::hasHosts("a.com", ""));
    EXPECT_FALSE(fp::hasHosts("a.com", "a.com\nc.com"));
    EXPECT_FALSE(fp::hasHosts("", "a.com"));
    EXPECT_FALSE(fp::hasHosts("aa.com", "a.com"));
}

TEST(ConnectPolicy, MailReachesItsPortsOnAnyServer) {
    for (uint16_t port : {25, 143, 465, 587, 993})
        EXPECT_TRUE(fp::mayConnect("com.freebsdx.mail", port)) << port;
    EXPECT_FALSE(fp::mayConnect("com.freebsdx.mail", 443));
    EXPECT_FALSE(fp::mayConnect("com.freebsdx.mail", 22));
}

TEST(ConnectPolicy, NoAppIsGivenAServerByTheDesktop) {
    for (const char* app : {"com.freebsdx.assistant", "com.freebsdx.weather", "com.freebsdx.maps", ""})
        for (uint16_t port : {443, 11434, 993})
            EXPECT_FALSE(fp::mayConnect(app, port)) << app << ":" << port;
}

TEST(UserServers, WhatAnEntryMayBe) {
    EXPECT_EQ(fp::serverEntry("api.anthropic.com", 443), "api.anthropic.com:443");
    EXPECT_EQ(fp::serverEntry("API.OpenAI.com", 443), "api.openai.com:443");
    EXPECT_EQ(fp::serverEntry("localhost", 11434), "localhost:11434");     // a model on this machine
    EXPECT_EQ(fp::serverEntry("192.168.1.20", 8080), "192.168.1.20:8080");  // or the next one
    EXPECT_EQ(fp::serverEntry("gpu-box.lan", 1234), "gpu-box.lan:1234");
    for (uint16_t port : {0, 22, 25, 80, 110, 143, 993, 1023})              // the system's services
        EXPECT_EQ(fp::serverEntry("example.com", port), "") << port;
    for (const char* no : {"", "a b.com", "evil.com:443", "user@evil.com", "x/y", "[::1]", ".com", "com.", "a..b",
                           "-a.com", "a.com\nb.com",
                           "a234567890123456789012345678901234567890123456789012345678901234.com"})
        EXPECT_EQ(fp::serverEntry(no, 443), "") << no;
}

TEST(UserServers, TheListKeepsWhatWasAgreedTo) {
    std::string list;
    list = fp::addServer(list, "api.anthropic.com:443");
    list = fp::addServer(list, "localhost:11434");
    list = fp::addServer(list, "api.anthropic.com:443");   // again: moved last, not doubled
    EXPECT_EQ(list, "localhost:11434 api.anthropic.com:443");
    EXPECT_TRUE(fp::hasServer(list, "localhost:11434"));
    EXPECT_TRUE(fp::hasServer(list, "api.anthropic.com:443"));
    EXPECT_FALSE(fp::hasServer(list, "api.anthropic.com:8443"));
    EXPECT_FALSE(fp::hasServer(list, "anthropic.com:443"));
    EXPECT_FALSE(fp::hasServer(list, "localhost:1143"));
    EXPECT_FALSE(fp::hasServer("", "localhost:11434"));
    for (int i = 0; i < 12; ++i) list = fp::addServer(list, "s" + std::to_string(i) + ".example.com:443");
    EXPECT_FALSE(fp::hasServer(list, "localhost:11434"));   // the oldest went
    EXPECT_TRUE(fp::hasServer(list, "s11.example.com:443"));
    size_t n = 1;
    for (char c : list) n += c == ' ';
    EXPECT_EQ(n, fp::kMaxUserServers);
}

TEST(UserServers, ACardForAServerIsntAnAppsHosts) {
    EXPECT_TRUE(fp::isServerEntry("localhost:11434"));
    EXPECT_FALSE(fp::isServerEntry("api.example.com"));
    EXPECT_FALSE(fp::isServerEntry("api.example.com\nimg.example.com"));
}

TEST(UserServers, OnlyALocalNameMayLeadSomewhereLocal) {
    // Named as local on purpose: a model on this machine or the local network.
    for (const char* yes : {"localhost", "LocalHost", "gpu.lan", "nas.local", "box.home", "ai.internal", "x.localhost",
                            "127.0.0.1", "10.0.0.5", "172.16.0.1", "172.31.255.254", "192.168.1.20"})
        EXPECT_TRUE(fp::serverMayBePrivate(yes)) << yes;
    // A public name or address: what it resolves to must be public too (no DNS rebinding).
    for (const char* no : {"api.anthropic.com", "my-ai.example.com", "localhost.example.com", "lan", "evil.com.lan.example",
                           "8.8.8.8", "172.32.0.1", "0.0.0.0", "224.0.0.1", "127.0.0.1.example.com", ""})
        EXPECT_FALSE(fp::serverMayBePrivate(no)) << no;
}

TEST(UserServers, WhatAPublicNameMustNotLeadTo) {
    // The addresses connectTo skips when the server was agreed to by a public name.
    auto v4 = [](const char* text) {
        struct sockaddr_in a{};
        a.sin_family = AF_INET;
        EXPECT_EQ(::inet_pton(AF_INET, text, &a.sin_addr), 1) << text;
        return a;
    };
    for (const char* priv : {"127.0.0.1", "10.1.2.3", "192.168.1.1", "172.20.0.1", "169.254.1.1", "0.0.0.0"}) {
        auto a = v4(priv);
        EXPECT_TRUE(fp::isPrivateAddress(reinterpret_cast<const struct sockaddr*>(&a))) << priv;
    }
    for (const char* pub : {"8.8.8.8", "160.79.104.10", "172.32.0.1"}) {
        auto a = v4(pub);
        EXPECT_FALSE(fp::isPrivateAddress(reinterpret_cast<const struct sockaddr*>(&a))) << pub;
    }
    struct sockaddr_in6 loop6{};
    loop6.sin6_family = AF_INET6;
    loop6.sin6_addr = in6addr_loopback;
    EXPECT_TRUE(fp::isPrivateAddress(reinterpret_cast<const struct sockaddr*>(&loop6)));
}

// A page's WebSocket: ws and wss stand for http and https, with the same addresses allowed.
TEST(FetchPolicyWebSocket, SchemesAndAddresses) {
    EXPECT_EQ(fp::webSocketHttpUrl("wss://kr-ss1.chat.naver.com/chat"), "https://kr-ss1.chat.naver.com/chat");
    EXPECT_EQ(fp::webSocketHttpUrl("WS://example.org:8080/x"), "http://example.org:8080/x");
    EXPECT_EQ(fp::webSocketHttpUrl("https://example.org/"), "");
    EXPECT_EQ(fp::webSocketHttpUrl("ftp://example.org/"), "");
    EXPECT_TRUE(fp::webUrlAllowed(fp::webSocketHttpUrl("wss://example.org/socket")));
    EXPECT_FALSE(fp::webUrlAllowed(fp::webSocketHttpUrl("wss://user@example.org/")));
    EXPECT_FALSE(fp::webUrlAllowed(fp::webSocketHttpUrl("ws://example.org:22/")));
}

TEST(FetchPolicyWebSocket, OriginsAndProtocols) {
    EXPECT_TRUE(fp::webSocketOriginAllowed("https://chzzk.naver.com"));
    EXPECT_TRUE(fp::webSocketOriginAllowed("http://localhost:8000"));
    EXPECT_TRUE(fp::webSocketOriginAllowed("null"));
    EXPECT_FALSE(fp::webSocketOriginAllowed(""));
    EXPECT_FALSE(fp::webSocketOriginAllowed("https://"));
    EXPECT_FALSE(fp::webSocketOriginAllowed("ftp://example.org"));
    EXPECT_FALSE(fp::webSocketOriginAllowed("https://example.org\r\nCookie: a=b"));
    EXPECT_FALSE(fp::webSocketOriginAllowed("https://example.org/path"));
    EXPECT_TRUE(fp::webSocketProtocolsAllowed(""));
    EXPECT_TRUE(fp::webSocketProtocolsAllowed("chat"));
    EXPECT_TRUE(fp::webSocketProtocolsAllowed("chat,v2.json"));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed("chat,"));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed(",chat"));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed("chat v2"));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed(std::string("chat\0x", 6)));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed("a\r\nb"));
    EXPECT_FALSE(fp::webSocketProtocolsAllowed(std::string(fp::kMaxWebSocketProtocols + 1, 'a')));
}

// The stream between the browser and xfetch: messages whole, whatever pieces they come
// in, and one claiming to be too long refused.
#include "shared/web_socket_stream.h"

TEST(WebSocketStream, MessagesInPieces) {
    namespace ws = fbx::shared::web_socket;
    const std::string bytes = ws::frame('O', "chat\n") + ws::frame('T', "hello") + ws::frame('B', std::string("\0\1", 2)) +
                              ws::frame('C', std::string(1, '\1') + ws::closePayload(1000, "bye"));
    ws::Reader r;
    std::vector<std::string> got;
    for (char c : bytes) {
        r.feed(std::string_view(&c, 1));
        while (auto m = r.next()) got.push_back(std::string(1, m->kind) + ":" + m->payload);
    }
    ASSERT_EQ(got.size(), 4u);
    EXPECT_EQ(got[0], "O:chat\n");
    EXPECT_EQ(got[1], "T:hello");
    EXPECT_EQ(got[2], std::string("B:\0\1", 4));
    EXPECT_EQ(ws::closeCode(std::string_view(got[3]).substr(3)), 1000);
    EXPECT_EQ(got[3].substr(5), "bye");
    EXPECT_FALSE(r.bad());
    EXPECT_EQ(ws::closePayload(0, std::string(200, 'x')).size(), 2 + ws::kMaxReason);

    ws::Reader small(8);
    small.feed(ws::frame('T', "too long a message"));
    EXPECT_FALSE(small.next().has_value());
    EXPECT_TRUE(small.bad());
}

// What the log says of an address: nothing of a page's, an app's server alone.
TEST(ToldUrl, KeepsWhatPeopleLookFor) {
    using fbx::xserver::toldUrl;
    EXPECT_EQ(toldUrl("https://search.example/?q=a+secret", true, false), "a page's address");
    EXPECT_EQ(toldUrl("https://nominatim.openstreetmap.org/search?q=home", false, false), "https://nominatim.openstreetmap.org");
    EXPECT_EQ(toldUrl("https://api.example?lat=37.5", false, false), "https://api.example");
    EXPECT_EQ(toldUrl("https://me:word@mail.example:993/x@y", false, false), "https://mail.example:993");
    EXPECT_EQ(toldUrl("a secret", false, false), "an address");
    EXPECT_EQ(toldUrl("https://search.example/?q=x", true, true), "https://search.example/?q=x");
}
