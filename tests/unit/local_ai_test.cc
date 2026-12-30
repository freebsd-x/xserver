// The AI on this computer, set up and removed: with made-up models from a made-up fetcher,
// in a folder of the test's own.
#include "xserver/local_ai.h"
#include "shared/autostart.h"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <iterator>
#include <sha256.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace fbx::xserver::localai;
namespace fs = std::filesystem;
namespace shared = fbx::shared;

namespace {

struct LocalAiTest : testing::Test {
    fs::path root;
    Piece big, small;
    void SetUp() override {
        char at[] = "/tmp/fbx-localai.XXXXXX";
        ASSERT_NE(::mkdtemp(at), nullptr);
        root = at;
        big = piece("models/big.gguf", std::string(300000, 'm') + "end");
        small = piece("speech.bin", "speech, small");
        // As fetch(1) is asked: the last is the address, a file of ours here; what's there already is gone on from.
        script("fetcher", "for a; do prev=$cur; cur=$a; [ \"$prev\" = -o ] && to=$a; done\n"
                          "echo \"$@\" >> " + (root / "asked").string() + "\n"
                          "[ -f \"$cur\" ] || exit 1\n"
                          "have=$(stat -f %z \"$to\" 2>/dev/null || echo 0)\n"
                          "if [ -f " + (root / "break").string() + " ]; then head -c 100000 \"$cur\" > \"$to\"; [ -f " + (root / "hang").string() + " ] && exec sleep 20; exit 1; fi\n"
                          "tail -c +$((have + 1)) \"$cur\" >> \"$to\"\n");
    }
    void TearDown() override { fs::remove_all(root); }

    void write(const fs::path& p, const std::string& text) const { fs::create_directories(p.parent_path()); std::ofstream(p) << text; }
    [[nodiscard]] static std::string read(const fs::path& p) { std::ifstream f(p); return {std::istreambuf_iterator<char>(f), {}}; }
    void script(const std::string& name, const std::string& text) const { write(root / name, "#!/bin/sh\n" + text); ::chmod((root / name).c_str(), 0755); }
    [[nodiscard]] Piece piece(const std::string& name, const std::string& text) const {
        const fs::path from = root / "server" / fs::path(name).filename();
        write(from, text);
        char sum[SHA256_DIGEST_STRING_LENGTH];
        ::SHA256_Data(text.data(), text.size(), sum);
        return {name, from.string(), sum, text.size()};
    }
    [[nodiscard]] Places places() const {
        Places at;
        at.data = (root / "data").string();
        at.autostart = (root / "autostart").string();
        at.programs = {(root / "none").string(), (root / "llama-server").string()};
        at.fetcher = {(root / "fetcher").string()};
        at.helper = {"/bin/sh", (root / "helper").string()};
        at.port = 1;                                         // (nothing's there)
        at.spare = 0;
        return at;
    }
};

// The app in a folder with anything in its name: what's started at sign-in is still it.
TEST_F(LocalAiTest, ItsStartedFromAFolderOfAnyName) {
    const fs::path odd = root / "My $HOME \"100%\" `x` \\apps";
    fs::create_directories(odd);
    Places at = places();
    at.helper = {"/bin/sh", (odd / "helper").string()};
    write(odd / "helper", "echo here > " + (root / "ran").string() + "\n");
    LocalAi ai(at, big, small);
    ASSERT_TRUE(ai.setUp(false)) << ai.status().why;
    shared::autostart::Entry e;
    ASSERT_TRUE(shared::autostart::parse(read(root / "autostart/freebsdx-local-model.desktop"), e));
    const std::string line = shared::autostart::commandLine(e.exec);
    EXPECT_EQ(std::system(line.c_str()), 0) << line;
    EXPECT_EQ(read(root / "ran"), "here\n") << line;
}

TEST_F(LocalAiTest, SetUpAndRemoved) {
    LocalAi ai(places(), big, small);
    EXPECT_EQ(ai.status().state, State::Absent);
    EXPECT_FALSE(ai.status().program);
    ASSERT_TRUE(ai.setUp(false)) << ai.status().why;
    EXPECT_EQ(read(root / "data/models/big.gguf"), read(root / "server/big.gguf"));
    EXPECT_EQ(ai.status().state, State::Stopped);
    EXPECT_FALSE(ai.status().speech);
    struct stat st{};
    ASSERT_EQ(::stat((root / "data/models/big.gguf").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);
    const std::string entry = read(root / "autostart/freebsdx-local-model.desktop");
    EXPECT_NE(entry.find("Exec=/bin/sh " + (root / "helper").string() + "\n"), std::string::npos) << entry;

    ASSERT_TRUE(ai.setUp(true));                             // the speech too: the model isn't fetched again
    EXPECT_TRUE(ai.status().speech);
    const std::string asked = read(root / "asked");
    EXPECT_EQ(std::count(asked.begin(), asked.end(), '\n'), 2) << asked;

    ASSERT_TRUE(ai.remove(false));
    EXPECT_EQ(ai.status().state, State::Absent);
    EXPECT_TRUE(ai.status().speech);
    EXPECT_FALSE(fs::exists(root / "autostart/freebsdx-local-model.desktop"));
    ASSERT_TRUE(ai.remove(true));
    EXPECT_FALSE(ai.status().speech);
}

TEST_F(LocalAiTest, GoneOnWithAfterABreak) {
    LocalAi ai(places(), big, small);
    write(root / "break", "");
    EXPECT_FALSE(ai.setUp(false));
    EXPECT_EQ(ai.status().state, State::Failed);
    EXPECT_NE(ai.status().why.find("goes on from there"), std::string::npos) << ai.status().why;
    EXPECT_EQ(fs::file_size(root / "data/models/big.gguf.part"), 100000u);
    EXPECT_FALSE(fs::exists(root / "data/models/big.gguf"));
    EXPECT_FALSE(fs::exists(root / "autostart/freebsdx-local-model.desktop"));
    fs::remove(root / "break");
    ASSERT_TRUE(ai.setUp(false)) << ai.status().why;
    EXPECT_EQ(read(root / "data/models/big.gguf"), read(root / "server/big.gguf"));
}

TEST_F(LocalAiTest, StoppedHalfway) {
    LocalAi ai(places(), big, small);
    write(root / "break", "");
    write(root / "hang", "");
    std::thread t([&] { EXPECT_FALSE(ai.setUp(false)); });
    for (int i = 0; i < 100 && ai.status().done < 100000; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(ai.status().state, State::Fetching);
    EXPECT_EQ(ai.status().done, 100000u);
    EXPECT_EQ(ai.status().all, big.bytes);
    EXPECT_FALSE(ai.setUp(false));                           // (one at a time)
    EXPECT_FALSE(ai.remove(false));
    ai.stop();
    t.join();
    EXPECT_EQ(ai.status().state, State::Absent);             // (not a failure: it was asked for)
    EXPECT_TRUE(fs::exists(root / "data/models/big.gguf.part"));
}

TEST_F(LocalAiTest, NotTheExpectedFile) {
    Piece other = big;
    other.sha256[0] = other.sha256[0] == '0' ? '1' : '0';
    LocalAi ai(places(), other, small);
    EXPECT_FALSE(ai.setUp(false));
    EXPECT_NE(ai.status().why.find("isn't the expected file"), std::string::npos) << ai.status().why;
    EXPECT_FALSE(fs::exists(root / "data/models/big.gguf"));
    EXPECT_FALSE(fs::exists(root / "data/models/big.gguf.part"));
}

TEST_F(LocalAiTest, NoNetworkAndNoRoom) {
    Piece gone = big;
    gone.url = (root / "server/nothing").string();
    LocalAi away(places(), gone, small);
    EXPECT_FALSE(away.setUp(false));
    EXPECT_NE(away.status().why.find("network"), std::string::npos) << away.status().why;
    Places full = places();
    full.spare = uint64_t{1} << 60;
    LocalAi ai(full, big, small);
    EXPECT_FALSE(ai.setUp(false));
    EXPECT_NE(ai.status().why.find("room"), std::string::npos) << ai.status().why;
}

TEST_F(LocalAiTest, StartedAndEnded) {
    LocalAi ai(places(), big, small);
    ASSERT_TRUE(ai.setUp(false));
    EXPECT_FALSE(ai.start());
    EXPECT_NE(ai.status().why.find("program"), std::string::npos);
    script("llama-server", "");
    script("helper", "echo $$ > " + (root / "pid").string() + "\nexec sleep 30\n");
    ASSERT_TRUE(ai.start());
    EXPECT_EQ(ai.status().state, State::Starting);
    EXPECT_TRUE(ai.status().program);
    for (int i = 0; i < 100 && read(root / "pid").empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int pid = std::atoi(read(root / "pid").c_str());
    ASSERT_GT(pid, 1);
    ASSERT_TRUE(ai.remove(false));
    EXPECT_NE(::kill(pid, 0), 0);
}

// Started at sign-in, so not by this one: ended too when it's deleted, and nothing else is.
TEST_F(LocalAiTest, OneStartedAtSignInEndsWhenDeleted) {
    LocalAi ai(places(), big, small);
    ASSERT_TRUE(ai.setUp(false));
    fs::copy_file("/bin/sh", root / "llama-server");
    const std::string run = (root / "llama-server").string() + " -c 'sleep 8; :' -m ", said = " >/dev/null 2>&1 & echo $! > ";
    ASSERT_EQ(std::system((run + (root / "data/models/big.gguf").string() + said + (root / "ours").string()).c_str()), 0);
    ASSERT_EQ(std::system((run + "/another/model.gguf" + said + (root / "other").string()).c_str()), 0);
    const int ours = std::atoi(read(root / "ours").c_str()), other = std::atoi(read(root / "other").c_str());
    ASSERT_GT(ours, 1);
    ASSERT_GT(other, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ASSERT_EQ(::kill(ours, 0), 0);
    ASSERT_TRUE(ai.remove(false));
    EXPECT_NE(::kill(ours, 0), 0);
    EXPECT_EQ(::kill(other, 0), 0);
    ::kill(other, SIGTERM);
}

TEST(LocalAiPieces, FromOneCommitWithASum) {
    for (const Piece& p : {model(), speech()}) {
        EXPECT_TRUE(p.url.starts_with("https://huggingface.co/")) << p.url;
        EXPECT_EQ(p.url.find("/resolve/main/"), std::string::npos) << p.url;
        EXPECT_EQ(p.sha256.size(), 64u);
        EXPECT_GT(p.bytes, 1u << 20);
    }
}

}  // namespace
