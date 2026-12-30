// WS-Discovery's answering half (wsd_answer.h), asked by its asking half (ws_discovery.h, as our
// Files asks), from the Probe to the name.
#include "xserver/wsd_answer.h"

#include <gtest/gtest.h>

using namespace fbx::xserver;

namespace {

wsd::Me book() {
    wsd::Me m;
    m.id = wsd::idFor("OSX");
    m.name = "OSX";
    m.instance = 1767000000;
    return m;
}

}  // namespace

TEST(WsdAnswer, FoundAndNamedByOurOwnAsker) {
    const wsd::Me me = book();
    // The network's question, as nearby.cc sends it.
    const auto asked = wsd::readAsked(wsd::probe("11111111-2222-4333-8444-555555555555"));
    ASSERT_TRUE(asked);
    EXPECT_EQ(asked->kind, wsd::Asked::Kind::Probe);
    EXPECT_EQ(asked->message_id, "urn:uuid:11111111-2222-4333-8444-555555555555");
    const std::string matches = wsd::answerUdp(me, *asked, "192.168.0.3", "aaaaaaaa-0000-4000-8000-000000000001", 2);
    ASSERT_FALSE(matches.empty());
    EXPECT_NE(matches.find("<wsa:RelatesTo>urn:uuid:11111111-2222-4333-8444-555555555555</wsa:RelatesTo>"), std::string::npos);

    // What the asker makes of it: a computer, and where to ask its name.
    const auto found = wsd::devices(matches);
    ASSERT_EQ(found.size(), 1u);
    EXPECT_EQ(found[0].id, wsd::urn(me));
    EXPECT_TRUE(found[0].computer);
    const auto place = wsd::whereToAsk(found[0], "192.168.0.3");
    ASSERT_TRUE(place);
    EXPECT_EQ(place->port, 5357);
    EXPECT_EQ(place->path, "/" + me.id);

    // The Get, over HTTP, and its answer.
    const std::string http = wsd::askName(found[0], *place, "192.168.0.3", "bbbbbbbb-0000-4000-8000-000000000002", "cccccccc-0000-4000-8000-000000000003");
    for (size_t cut = 0; cut + 1 < http.size(); cut += 37) {
        const auto part = wsd::readRequest(std::string_view(http).substr(0, cut));
        EXPECT_FALSE(part.complete) << cut;
        EXPECT_FALSE(part.broken) << cut;
    }
    const auto req = wsd::readRequest(http);
    ASSERT_TRUE(req.complete);
    EXPECT_EQ(req.path, "/" + me.id);
    const auto get = wsd::readAsked(req.body);
    ASSERT_TRUE(get);
    EXPECT_EQ(get->kind, wsd::Asked::Kind::Get);
    const std::string meta = wsd::getResponse(me, *get, "dddddddd-0000-4000-8000-000000000004");
    ASSERT_FALSE(meta.empty());
    EXPECT_EQ(wsd::computerName(wsd::bodyOf(wsd::httpAnswer(meta))), "OSX");
    EXPECT_NE(meta.find("<pub:Computer>OSX/Workgroup:WORKGROUP</pub:Computer>"), std::string::npos);
}

TEST(WsdAnswer, OnlyWhatsOurs) {
    const wsd::Me me = book();
    // A Probe for printers: not us.
    const std::string printers = "<soap:Envelope><soap:Header><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action>"
                                 "<wsa:MessageID>urn:uuid:1</wsa:MessageID></soap:Header><soap:Body><wsd:Probe><wsd:Types>wsdp:Device wprt:PrintDeviceType</wsd:Types>"
                                 "</wsd:Probe></soap:Body></soap:Envelope>";
    auto a = wsd::readAsked(printers);
    ASSERT_TRUE(a);
    EXPECT_FALSE(wsd::answerUdp(me, *a, "192.168.0.3", "x", 1).empty());   // (wsdp:Device is among them: we are one)
    a = wsd::readAsked("<soap:Envelope><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action>"
                       "<wsa:MessageID>urn:uuid:2</wsa:MessageID><wsd:Types>wprt:PrintDeviceType</wsd:Types></soap:Envelope>");
    ASSERT_TRUE(a);
    EXPECT_TRUE(wsd::answerUdp(me, *a, "192.168.0.3", "x", 1).empty());
    // A Resolve: for us, or not.
    const auto resolve = [&](std::string addr) {
        return wsd::readAsked("<soap:Envelope><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Resolve</wsa:Action>"
                              "<wsa:MessageID>urn:uuid:3</wsa:MessageID><wsd:Resolve><wsa:EndpointReference><wsa:Address>" + addr +
                              "</wsa:Address></wsa:EndpointReference></wsd:Resolve></soap:Envelope>");
    };
    ASSERT_TRUE(resolve(wsd::urn(me)));
    EXPECT_NE(wsd::answerUdp(me, *resolve(wsd::urn(me)), "192.168.0.3", "x", 1).find("ResolveMatch"), std::string::npos);
    EXPECT_TRUE(wsd::answerUdp(me, *resolve("urn:uuid:someone-else"), "192.168.0.3", "x", 1).empty());
    // A Get for another device: nothing.
    wsd::Asked g;
    g.kind = wsd::Asked::Kind::Get;
    g.message_id = "urn:uuid:4";
    g.address = "urn:uuid:someone-else";
    EXPECT_TRUE(wsd::getResponse(me, g, "x").empty());
    // What isn't a question: no answer, and nothing of it echoed.
    EXPECT_FALSE(wsd::readAsked(""));
    EXPECT_FALSE(wsd::readAsked("<!DOCTYPE x [<!ENTITY a \"b\">]><a/>"));
    EXPECT_FALSE(wsd::readAsked("<soap:Envelope><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action></soap:Envelope>"));
    const auto evil = wsd::readAsked("<soap:Envelope><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action>"
                                     "<wsa:MessageID>urn:uuid:5</wsa:MessageID><x>\"</x></soap:Envelope>");
    ASSERT_TRUE(evil);
    EXPECT_FALSE(wsd::readAsked("<soap:Envelope><wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action>"
                                "<wsa:MessageID>urn:uuid:&lt;/wsa:RelatesTo&gt;</wsa:MessageID></soap:Envelope>"));   // (an id that isn't plain)
}

TEST(WsdAnswer, HelloByeAndRequests) {
    const wsd::Me me = book();
    const std::string h = wsd::hello(me, "192.168.0.3", "e", 1);
    EXPECT_NE(h.find("<wsd:XAddrs>http://192.168.0.3:5357/" + me.id + "</wsd:XAddrs>"), std::string::npos);
    EXPECT_NE(h.find("MessageNumber=\"1\""), std::string::npos);
    EXPECT_NE(wsd::bye(me, "f", 2).find("<wsd:Bye>"), std::string::npos);
    EXPECT_EQ(wsd::idFor("OSX"), wsd::idFor("OSX"));
    EXPECT_NE(wsd::idFor("OSX"), wsd::idFor("OSY"));
    EXPECT_EQ(wsd::idFor("OSX")[14], '4');
    EXPECT_TRUE(wsd::readRequest("GET / HTTP/1.1\r\n\r\n").broken);
    EXPECT_TRUE(wsd::readRequest("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n").broken);
    EXPECT_TRUE(wsd::readRequest("POST / HTTP/1.1\r\nContent-Length: 99999999\r\n\r\n").broken);
    EXPECT_TRUE(wsd::readRequest("POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n").broken);
    EXPECT_TRUE(wsd::readRequest(std::string(9000, 'a')).broken);
    const auto ok = wsd::readRequest("POST /x HTTP/1.1\r\ncontent-length: 3\r\n\r\nabc");
    EXPECT_TRUE(ok.complete);
    EXPECT_EQ(ok.body, "abc");
    wsd::Me odd = me;
    odd.workgroup = "A<B&C";
    wsd::Asked g;
    g.kind = wsd::Asked::Kind::Get;
    g.message_id = "urn:uuid:4";
    g.address = wsd::urn(me);
    EXPECT_NE(wsd::getResponse(odd, g, "x").find("Workgroup:A&lt;B&amp;C"), std::string::npos);
    // Random bytes never crash the readers.
    uint32_t x = 99;
    for (int i = 0; i < 20000; ++i) {
        std::string b(20 + i % 200, ' ');
        for (auto& c : b) { x = x * 1103515245 + 12345; c = "<>/:\"' aAbx=\r\nPOST"[(x >> 16) % 17]; }
        (void)wsd::readAsked(b);
        (void)wsd::readRequest(b);
    }
}
