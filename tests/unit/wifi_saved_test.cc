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

TEST(WifiSaved, TheSupplicantsList) {
    auto n = parseListNetworks("network id / ssid / bssid / flags\n"
                               "0\tHome\tany\t[CURRENT]\n"
                               "1\t\\xec\\xa7\\x91\tany\t[DISABLED]\n"
                               "2\tA \\\"b\\\" \\\\\tany\t\n"
                               "junk\n3\n");
    ASSERT_EQ(n.size(), 3u);
    EXPECT_EQ(n[0].ssid, "Home");
    EXPECT_TRUE(n[0].current);
    EXPECT_FALSE(n[0].disabled);
    EXPECT_EQ(n[1].ssid, "집");
    EXPECT_TRUE(n[1].disabled);
    EXPECT_EQ(n[2].ssid, "A \"b\" \\");
    EXPECT_EQ(n[2].id, "2");
    EXPECT_TRUE(parseListNetworks("FAIL\n").empty());
}
