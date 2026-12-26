// Running the installer's plan (install_run.h) against made-up ops: progress that
// only goes forward, a failed step that lets go of the disk and says why, cancel,
// and the answers' text.

#include "xserver/install_run.h"

#include <gtest/gtest.h>

using namespace fbx::xserver::install;

namespace {

Answers good() {
    Answers a;
    a.disk = "nda0"; a.disk_bytes = 256 * kGiB; a.disk_model = "SAMSUNG 256"; a.disk_serial = "S4AA"; a.login = "sam"; a.full_name = "Sam Lee";
    a.password_hash = "$6$abcdefgh$" + std::string(86, 'x'); a.packages = "/repos"; a.memory = 8 * kGiB;
    return a;
}

class MadeUp final : public RunOps {
public:
    std::string fail, cancel_at;
    std::vector<std::string> ran, logged, written;
    std::vector<Status> said;
    bool cancel = false;
    int run(const std::vector<std::string>& argv, const std::string&, const std::function<void(std::string_view)>& line) override {
        std::string c;
        for (const auto& a : argv) c += a + " ";
        ran.push_back(c);
        if (!cancel_at.empty() && c.find(cancel_at) != std::string::npos) { cancel = true; return -1; }
        if (c.find(" install ") != std::string::npos) for (int i = 1; i <= 10; ++i) line("[" + std::to_string(i) + "/10] Extracting x");
        if (!fail.empty() && c.find(fail) != std::string::npos) { line("first"); line("no space left on device"); line(""); return 1; }
        return 0;
    }
    bool write(const std::string& p, const std::string&) override { written.push_back(p); return fail != p; }
    void publish(const Status& s) override { said.push_back(s); }
    void log(const std::string& l) override { logged.push_back(l); }
    bool cancelled() override { return cancel; }
};

using S = Status::State;

TEST(InstallRun, ToTheEnd) {
    MadeUp ops;
    const auto steps = plan(good());
    EXPECT_EQ(execute(steps, ops).state, S::Done);
    EXPECT_EQ(ops.ran.size() + ops.written.size(), steps.size());
    int last = 0;
    for (const auto& s : ops.said) { EXPECT_GE(s.percent, last); last = s.percent; }
    EXPECT_EQ(last, 100);
    EXPECT_LT(ops.said[ops.said.size() - 2].percent, 100);     // not before it is
    for (const auto& l : ops.logged) EXPECT_EQ(l.find("$6$"), std::string::npos) << l;
}

TEST(InstallRun, AFailedStepLetsGoAndSaysWhy) {
    MadeUp ops;
    ops.fail = "zpool create";
    const Status s = execute(plan(good()), ops);
    EXPECT_EQ(s.state, S::Failed);
    EXPECT_EQ(s.error, "no space left on device");
    EXPECT_EQ(s.say, "Preparing the disk");
    const size_t after = letGo().size();
    ASSERT_GT(ops.ran.size(), after);
    EXPECT_NE(ops.ran[ops.ran.size() - after - 1].find("zpool create"), std::string::npos);     // nothing after it but…
    EXPECT_NE(ops.ran.back().find("zpool export -f"), std::string::npos);
    EXPECT_EQ(ops.said.back().state, S::Failed);
}

TEST(InstallRun, HarmlessFailuresGoOn) {
    for (const char* f : {"gpart destroy", "efibootmgr"}) { MadeUp ops; ops.fail = f; EXPECT_EQ(execute(plan(good()), ops).state, S::Done) << f; }
    MadeUp ops;
    ops.fail = "/tmp/fbx-target/etc/rc.conf";
    EXPECT_EQ(execute(plan(good()), ops).error, "Could not write /tmp/fbx-target/etc/rc.conf");
}

TEST(InstallRun, Cancelled) {
    MadeUp ops;
    ops.cancel_at = " install ";
    EXPECT_EQ(execute(plan(good()), ops).state, S::Cancelled);
    EXPECT_NE(ops.ran.back().find("zpool export -f"), std::string::npos);
    EXPECT_TRUE(ops.written.empty());
    MadeUp first;
    first.cancel = true;                                     // before anything: no step run
    execute(plan(good()), first);
    EXPECT_EQ(first.ran.size(), letGo().size());
}

TEST(InstallRun, PkgsOwnProgress) {
    EXPECT_DOUBLE_EQ(pkgProgress("[5/20] Installing glib-2.88...").value_or(-1), 0.25);
    EXPECT_DOUBLE_EQ(pkgProgress("[fbx-target] [20/20] Extracting x").value_or(-1), 1.0) << "with the root's name first";
    for (const char* l : {"", "Extracting", "[a/b]", "[3/0]", "[9/5]", "[/]", "a/b]["}) EXPECT_FALSE(pkgProgress(l)) << l;
}

TEST(InstallRun, AnswersAsText) {
    std::string wrong;
    const auto a = readAnswers("disk=nda0\ndisk_bytes=256060514304\ndisk_model=SAMSUNG 256\ndisk_serial=S4 = AA\nlogin=sam\nfull_name=이샘 = x\nroot_password=1\n\ntimezone=Asia/Seoul\nclock_local=1", wrong);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->disk_bytes, 256060514304u);
    EXPECT_EQ(a->full_name, "이샘 = x");
    EXPECT_EQ(a->disk_model, "SAMSUNG 256");
    EXPECT_EQ(a->disk_serial, "S4 = AA");
    EXPECT_TRUE(a->root_password);
    EXPECT_TRUE(a->clock_local);
    EXPECT_FALSE(readAnswers("disk=nda0", wrong)->clock_local);     // (not said: not so)
    EXPECT_EQ(a->timezone, "Asia/Seoul");
    for (const char* t : {"disk", "disk=a\ndisk=b", "disk_bytes=12x", "disk_bytes=-1", "root_password=yes", "clock_local=yes", "packages=/tmp/mine", "drivers=x", "nonsense=1", "login=sam\r", "full_name=a\tb", "hostname=x\x7f"}) {
        wrong.clear();
        EXPECT_FALSE(readAnswers(t, wrong)) << t;
        EXPECT_FALSE(wrong.empty()) << t;
    }
}

// The error is shown and written down: a line that isn't an answer may be a piece of a secret.
TEST(InstallRun, WhatIsWrongNeverQuotesALine) {
    std::string wrong;
    EXPECT_FALSE(readAnswers("disk=nda0\n$6$salt$hash", wrong));
    EXPECT_EQ(wrong, "?");
    EXPECT_FALSE(readAnswers("password_hash=$6$a\rb", wrong));
    EXPECT_EQ(wrong, "?");
}

TEST(InstallRun, TheLogsLastLines) {
    using V = std::vector<std::string>;
    EXPECT_EQ(lastLines("a\nb\nc\n", 2), (V{"b", "c"}));
    EXPECT_EQ(lastLines("a\n\nb", 9), (V{"a", "", "b"}));       // (one still being written, too)
    EXPECT_EQ(lastLines("", 5), V{});
    EXPECT_EQ(lastLines("\n", 5), V{});
    EXPECT_EQ(lastLines("a\tb\x1b[0m\n", 1), (V{"a b [0m"}));
    EXPECT_EQ(lastLines("한글\n", 1, 4), (V{"한"}));              // (three bytes each: not half of one)
}

TEST(InstallRun, StatusAndDisksReadBack) {
    Status s;
    s.state = S::Failed; s.percent = 41; s.say = "Copying FreeBSD-X"; s.error = "a=b: no space";
    const auto r = readStatus(s.text() + "pid=77\n");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->status.text(), s.text());
    EXPECT_EQ(r->pid, 77);
    for (const char* t : {"", "percent=3\n", "state=odd\n"}) EXPECT_FALSE(readStatus(t)) << t;
    const auto l = readDisks("live\t1\nnda0\t256060514304\t\tSAMSUNG 256\tS4AA\nda0\t32000000000\tIn use now\t\ncd0\t1\t\t\nada0\tx\t\t\n");
    EXPECT_TRUE(l.live);
    ASSERT_EQ(l.disks.size(), 2u);
    EXPECT_EQ(l.disks[0].model, "SAMSUNG 256");
    EXPECT_EQ(l.disks[0].serial, "S4AA");
    EXPECT_EQ(l.disks[1].why_not, "In use now");
    EXPECT_EQ(l.disks[1].serial, "");
    EXPECT_FALSE(readDisks("").live);
    EXPECT_FALSE(l.bios);
    const auto old = readDisks("live\t1\nbios\t1\nada0\t256060514304\t\tOLD ONE\n");
    EXPECT_TRUE(old.live && old.bios);
    ASSERT_EQ(old.disks.size(), 1u);          // ("bios" is no disk)
}

} // namespace
