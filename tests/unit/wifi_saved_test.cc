// Saved Wi-Fi networks: reading wpa_supplicant's list and editing its file.
#include "xserver/wifi_saved.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::wifi;

namespace {
const std::string kConf =
    "# mine\n"
    "ctrl_interface=/var/run/wpa_supplicant\n"
    "network={\n"
    "\tssid=\"Home\"\n"
    "\tpsk=\"has } and network={ in it\"\n"
    "}\n"
    "\n"
    "#network={\n"
    "#\tssid=\"Old\"\n"
    "#}\n"
    "network={\n"
    "\tdisabled=1\n"
    "\tssid=eca791\n"                 // 집
    "\tpsk=0123\n"
    "}\n"
    "network={\n"
    "  ssid=P\"Caf\\xc3\\xa9 \\\"2\\\"\"\n"
    "  key_mgmt=NONE\n"
    "}\n";
std::string edit(std::string_view ssid, SavedEdit e, bool want, const std::string& text = kConf) {
    bool found = !want;
    std::string out = editSaved(text, ssid, e, found);
    EXPECT_EQ(found, want) << ssid;
    return out;
}
std::string without(std::string from, const std::string& part) {
    const size_t p = from.find(part);
    EXPECT_NE(p, std::string::npos);
    return from.erase(p, part.size());
}
}  // namespace

TEST(WifiSaved, ForgetTakesOutThatNetworkOnly) {
    EXPECT_EQ(edit("Home", SavedEdit::Forget, true),
              without(kConf, "network={\n\tssid=\"Home\"\n\tpsk=\"has } and network={ in it\"\n}\n"));
    EXPECT_EQ(edit("집", SavedEdit::Forget, true),
              without(kConf, "network={\n\tdisabled=1\n\tssid=eca791\n\tpsk=0123\n}\n"));
    EXPECT_EQ(edit("Café \"2\"", SavedEdit::Forget, true),
              without(kConf, "network={\n  ssid=P\"Caf\\xc3\\xa9 \\\"2\\\"\"\n  key_mgmt=NONE\n}\n"));
}

TEST(WifiSaved, NothingMatchesNothingChanges) {
    for (const char* none : {"home", "Hom", "Old", "eca791", "", "has } and network={ in it"})
        EXPECT_EQ(edit(none, SavedEdit::Forget, false), kConf) << none;
    EXPECT_EQ(edit("Home", SavedEdit::Forget, false, ""), "");
}

TEST(WifiSaved, AutoConnect) {
    const std::string off = edit("Home", SavedEdit::AutoOff, true);
    EXPECT_EQ(without(off, "\tdisabled=1\n}\n\n#"), without(kConf, "}\n\n#"));
    EXPECT_EQ(edit("Home", SavedEdit::AutoOn, true, off), kConf) << "and back again";
    EXPECT_EQ(edit("Home", SavedEdit::AutoOff, true, off), off) << "once, not twice";
    EXPECT_EQ(edit("집", SavedEdit::AutoOn, true), without(kConf, "\tdisabled=1\n"));
}

TEST(WifiSaved, AFileThatMakesNoSenseIsLeftAlone) {
    const std::string cut = "network={\n\tssid=\"Home\"\n";
    EXPECT_EQ(edit("Home", SavedEdit::Forget, false, cut), cut);
    const std::string no_end = "network={\n\tssid=\"Home\"\n}";   // no line end at the end
    EXPECT_EQ(edit("Home", SavedEdit::Forget, true, no_end), "");
    EXPECT_EQ(edit("Home", SavedEdit::AutoOff, true, no_end), "network={\n\tssid=\"Home\"\n\tdisabled=1\n}");
}

TEST(WifiSaved, SavingANetwork) {
    const std::string k1(64, '1'), k2(64, '2');
    auto save = [](const std::string& text, const char* hex, const std::string& key, Saved want) {
        Saved got{};
        std::string out = saveNetwork(text, hex, key, got);
        EXPECT_EQ(got, want) << hex;
        if (want != Saved::Ok) EXPECT_EQ(out, text);
        return out;
    };
    // A new one goes at the end, and everything else stays.
    const std::string office = save(kConf, "4f6666696365", k1, Saved::Ok);
    EXPECT_EQ(office, kConf + "network={\n\tssid=4f6666696365\n\tpsk=" + k1 + "\n}\n");
    EXPECT_EQ(save("# no line end", "4f70656e", "", Saved::Ok), "# no line end\nnetwork={\n\tssid=4f70656e\n\tkey_mgmt=NONE\n}\n");
    const auto nets = parseWpaSupplicant(office);
    EXPECT_EQ(nets.back().security, 1u);
    // Again, with another password: in its place, not twice.
    EXPECT_EQ(save(office, "4f6666696365", k2, Saved::Ok), kConf + "network={\n\tssid=4f6666696365\n\tpsk=" + k2 + "\n}\n");
    // "Don't join on its own" stays.
    EXPECT_NE(save(kConf, "eca791", k1, Saved::Ok).find("network={\n\tdisabled=1\n\tssid=eca791\n\tpsk=" + k1 + "\n}\n"), std::string::npos);
    // An open network with the name of one that has a password doesn't replace it.
    save(kConf, "486f6d65", "", Saved::Protected);
    // Neither is a company's login, or WPA3, replaced by a password.
    save("network={\n\tssid=\"W\"\n\tkey_mgmt=WPA-EAP\n\tidentity=\"me\"\n}\n", "57", k1, Saved::Protected);
    save("network={\n\tssid=\"W\"\n\tkey_mgmt=SAE\n\tsae_password=\"x\"\n}\n", "57", k1, Saved::Protected);
    save("network={\n\tssid=\"Home\"\n", "57", k1, Saved::Unreadable);
}

TEST(WifiSaved, JoinedMeansThisNetwork) {
    const char* st = "bssid=00:11:22:33:44:55\nfreq=5180\nssid=Home\nid=12\nwpa_state=COMPLETED\nip_address=192.168.0.3\n";
    EXPECT_TRUE(joined(st, "12"));
    EXPECT_FALSE(joined(st, "1"));
    EXPECT_FALSE(joined("id=12\nwpa_state=4WAY_HANDSHAKE\n", "12"));
    EXPECT_FALSE(joined("", "0"));
}

TEST(WifiSaved, TheSupplicantsList) {
    auto n = parseListNetworks("network id / ssid / bssid / flags\n"
                               "0\tHome\tany\t[CURRENT]\n"
                               "1\t\\xec\\xa7\\x91\tany\t[DISABLED]\n"
                               "2\tA \\\"b\\\" \\\\\tany\t\n"
                               "4\tWrong\tany\t[TEMP-DISABLED]\n"
                               "junk\n3\n");
    ASSERT_EQ(n.size(), 4u);
    EXPECT_TRUE(n[3].refused);
    EXPECT_FALSE(n[3].disabled);        // (joined on its own again, later)
    EXPECT_FALSE(n[0].refused || n[1].refused || n[2].refused);
    EXPECT_EQ(n[0].ssid, "Home");
    EXPECT_TRUE(n[0].current);
    EXPECT_FALSE(n[0].disabled);
    EXPECT_EQ(n[1].ssid, "집");
    EXPECT_TRUE(n[1].disabled);
    EXPECT_EQ(n[2].ssid, "A \"b\" \\");
    EXPECT_EQ(n[2].id, "2");
    EXPECT_TRUE(parseListNetworks("FAIL\n").empty());
}
