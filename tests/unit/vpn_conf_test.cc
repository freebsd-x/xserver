// The WireGuard configurations xsessiond takes: none that could run a command or say
// anything but keys, addresses and numbers.
#include "xserver/vpn_conf.h"
#include <gtest/gtest.h>

using namespace fbx::xserver::vpn;

namespace {
const std::string kA = "YAnz5TF+lXXJte14tji3zlMNq+hd2rYUIgJBgB3fBmk=";
const std::string kB = "xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=";
const std::string kGood =
    "# from a provider\r\n[Interface]\r\nPrivateKey = " + kA + "\r\nAddress = 10.2.0.2/32, fd00::2/128\r\n"
    "DNS = 10.2.0.1, corp.example\r\nMTU = 1400\r\n\r\n[Peer]\r\nPublicKey = " + kB + "\r\n"
    "AllowedIPs = 0.0.0.0/0, ::/0\r\nEndpoint = vpn.example.com:51820 # here\r\nPersistentKeepalive = 25\r\n";
Result with(std::string extra_interface, std::string extra_peer = "") {
    Conf c;
    return parse("[Interface]\nPrivateKey=" + kA + "\nAddress=10.0.0.2/24\n" + extra_interface +
                 "\n[Peer]\nPublicKey=" + kB + "\nAllowedIPs=10.0.0.0/24\n" + extra_peer + "\n", c);
}
}  // namespace

TEST(VpnConf, ReadsWhatProvidersGive) {
    Conf c;
    ASSERT_EQ(parse(kGood, c), Result::Ok);
    EXPECT_EQ(c.address.size(), 2u);
    ASSERT_EQ(c.dns.size(), 1u);                      // the search domain is left out
    EXPECT_EQ(c.dns[0].ip, "10.2.0.1");
    EXPECT_EQ(c.mtu, 1400);
    ASSERT_EQ(c.peers.size(), 1u);
    EXPECT_EQ(c.peers[0].endpoint, "vpn.example.com:51820");
    EXPECT_EQ(c.peers[0].allowed[1].bits, 0);
    // What's kept reads back the same; what wg gets has only its own settings.
    Conf again;
    ASSERT_EQ(parse(write(c, true), again), Result::Ok);
    EXPECT_EQ(write(again, true), write(c, true));
    EXPECT_EQ(write(c, false).find("DNS"), std::string::npos);
    EXPECT_EQ(write(c, false).find("Address"), std::string::npos);
}

TEST(VpnConf, CommandsAreRefused) {
    for (const char* k : {"PostUp", "PreUp", "PreDown", "PostDown", "postup", "POSTUP ", "\tPostUp"})
        EXPECT_EQ(with(std::string(k) + " = touch /tmp/x"), Result::HasCommands) << k;
}

TEST(VpnConf, AnythingElseIsToo) {
    EXPECT_EQ(with(""), Result::Ok);
    for (const char* line : {"Address=10.0.0.2/33", "Address=10.0.0.2;id", "Address=-a", "MTU=-1", "MTU=99999", "MTU=1",
                             "ListenPort=70000", "Table=off", "FwMark=1", "Nonsense=1", "just words", "[Other]", "[Interface]"})
        EXPECT_EQ(with(line), Result::Invalid) << line;
    for (const char* line : {"Endpoint=a b:1", "Endpoint=$(id):1", "Endpoint=host", "Endpoint=host:0", "Endpoint=-h:1", "Endpoint=[zz]:1",
                             "AllowedIPs=127.0.0.0/8", "AllowedIPs=::1/128", "AllowedIPs=all", "PresharedKey=short", "PostUp=id"})
        EXPECT_EQ(with("", line), Result::Invalid) << line;
    EXPECT_EQ(with("", "Endpoint=[2001:db8::1]:51820"), Result::Ok);
    Conf c;
    EXPECT_EQ(parse("", c), Result::Invalid);
    EXPECT_EQ(parse("[Interface]\nPrivateKey=" + kA + "\nAddress=10.0.0.2/24\n", c), Result::Invalid);     // no peer
    EXPECT_EQ(parse(std::string(20000, '#'), c), Result::Invalid);
}

TEST(VpnConf, Names) {
    EXPECT_EQ(nameFrom("/home/me/Downloads/mullvad-se1.conf"), "mullvad-se1");
    EXPECT_EQ(nameFrom("My VPN (1).conf"), "MyVPN1");
    EXPECT_EQ(nameFrom("../../etc/x;rm.conf"), "xrm");
    EXPECT_EQ(nameFrom("1.conf"), "wg1");
    EXPECT_EQ(nameFrom("a-very-long-name-for-a-vpn.conf").size(), 15u);
    for (const char* n : {"", "-a", "0wg", "a b", "a/b", "../x", "sixteen-letters0"}) EXPECT_FALSE(ifaceName(n)) << n;
    std::string name;
    Conf c;
    EXPECT_TRUE(parseImport("wg0\n" + kGood, name, c));
    EXPECT_FALSE(parseImport("../wg0\n" + kGood, name, c));
    EXPECT_FALSE(parseImport(kGood, name, c));
}
