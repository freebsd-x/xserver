// The first start of a computer nobody uses (first_person.h): who may be made an administrator with
// no password asked, and when: once, from the sign-in screen, on a marked computer.
#include "xserver/first_person.h"
#include <gtest/gtest.h>

using namespace fbx::xserver;
using namespace fbx::xserver::firstperson;

namespace {
const std::string kHash = "$6$abcdefgh$" + std::string(86, 'x');
const std::string kGood = "login=mina\nfull_name=Mina Kim\npassword_hash=" + kHash + "\nhostname=mina-pc\nkeyboard=kr\nlocale=ko_KR.UTF-8\ntimezone=Asia/Seoul\n";
const std::string kSystemOnly = "root:*:0:0:Charlie &:/root:/bin/sh\nxgreeter:*:971:971:x:/var/db/xgreeter:/usr/sbin/nologin\nnobody:*:65534:65534:x:/:/usr/sbin/nologin\n";
}

TEST(FirstPerson, OnlyOnceAndOnlyFromTheSignInScreen) {
    const auto none = accounts::readPasswd(kSystemOnly);
    const auto some = accounts::readPasswd(kSystemOnly + "sam:*:1001:1001:Sam:/home/sam:/bin/sh\n");
    EXPECT_TRUE(mayAsk(true, none, 971, 971));
    EXPECT_FALSE(mayAsk(false, none, 971, 971));          // not a computer that was reset
    EXPECT_FALSE(mayAsk(true, some, 971, 971));           // somebody is there
    EXPECT_FALSE(mayAsk(true, none, 971, 1001));
    EXPECT_FALSE(mayAsk(true, none, 971, 0));
    EXPECT_FALSE(mayAsk(true, none, std::nullopt, 971));
    EXPECT_FALSE(mayAsk(true, none, 0, 0));
}

TEST(FirstPerson, Answers) {
    const auto a = read(kGood);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->login, "mina"); EXPECT_EQ(a->timezone, "Asia/Seoul"); EXPECT_FALSE(a->clock_local);
    EXPECT_TRUE(read(kGood + "clock_local=1\n")->clock_local);
    for (const std::string no : {std::string(), kGood + "login=sam\n", kGood + "shell=/bin/csh\n", kGood + "clock_local=yes\n", kGood + "odd\n"}) EXPECT_FALSE(read(no)) << no;
    const auto with = [](const std::string& from, const std::string& to) { std::string s = kGood; s.replace(s.find(from), from.size(), to); return s; };
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{{"login=mina", "login=root"}, {"login=mina", "login=-n"}, {"login=mina", "login=Mina"},
             {"login=mina", "login=a234567890123456789"}, {"Mina Kim", "a:0:0"}, {kHash, "secret"}, {"mina-pc", "a b"}, {"mina-pc", "x\" y"}, {"Asia/Seoul", "../../etc/passwd"},
             {"=kr\n", "=\n"}, {"ko_KR.UTF-8", "ko KR"}, {"timezone=Asia/Seoul\n", ""}}) EXPECT_FALSE(read(with(from, to))) << from << " > " << to;
}

TEST(FirstPerson, TheAccountIsLast) {
    const auto p = steps(*read(kGood));
    int made = -1, unmark = -1;
    for (size_t i = 0; i < p.size(); ++i) {
        for (const auto& w : p[i].argv) EXPECT_EQ(w.find("$6$"), std::string::npos);
        if (p[i].kind == install::Step::Kind::Run) EXPECT_EQ(p[i].argv[0].front(), '/');
        if (!p[i].argv.empty() && p[i].argv[0] == "/usr/sbin/pw") { made = int(i); EXPECT_EQ(p[i].input, kHash + "\n"); EXPECT_FALSE(p[i].may_fail); }
        if (!p[i].argv.empty() && p[i].argv.back() == recovery::kNewComputer) unmark = int(i);
    }
    EXPECT_EQ(made, int(p.size()) - 2);
    EXPECT_EQ(unmark, int(p.size()) - 1);
}
