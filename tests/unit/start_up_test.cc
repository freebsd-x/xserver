// Starting up (xserver/start_up.h): the report's lines, the list of files for reading ahead
// and how it ages, which files of a process are listed, and the reading itself.
#include "xserver/start_up.h"
#include <gtest/gtest.h>
#include <cstring>
#include <filesystem>

namespace fbx::xserver::startup {
namespace {

TEST(StartReport, StagesAreSaidInOrderAndWhatFollowsSigningInIsCountedFromIt) {
    Stages s;
    s.reached("graphics ready", 1340);
    s.reached("sign-in screen", 2050);
    s.reached("sign-in screen", 9000);      // (again: the first time counts)
    s.reached("signed in", 9500);
    s.reached("taskbar", 10750);
    EXPECT_TRUE(s.has("taskbar"));
    EXPECT_FALSE(s.has("nothing"));
    EXPECT_EQ(s.line(), "graphics ready after 1.3 s, sign-in screen after 2.0 s, signed in after 9.5 s, taskbar 1.2 s after that");
}

TEST(StartReport, WithoutASignInScreenEveryStageIsFromTheStart) {
    Stages s;
    s.reached("running", 400);
    s.reached("taskbar", 900);
    EXPECT_EQ(s.line(), "running after 0.4 s, taskbar after 0.9 s");
}

TEST(StartReport, TheFirstOfEachProgramInTheOrderTheyStarted) {
    const auto firsts = firstOfEach({{"ntpd", 43}, {"wpa_supplicant", 20}, {"dhclient", 42}, {"dhclient", 43}, {"webcamd", 35}});
    EXPECT_EQ(firsts, (std::vector<Earlier>{{"wpa_supplicant", 20}, {"webcamd", 35}, {"dhclient", 42}, {"ntpd", 43}}));
    EXPECT_EQ(earlierLine(163, firsts), "the desktop began 163 s after the kernel; started before it, in seconds after the kernel: "
                                        "wpa_supplicant 20, webcamd 35, dhclient 42, ntpd 43");
    EXPECT_EQ(earlierLine(5, {}), "the desktop began 5 s after the kernel");
    EXPECT_EQ(firstOfEach({{"a", 1}, {"b", 2}, {"c", 3}}, 2).size(), 2u);
}

TEST(StartReport, TheSystemsProgramsAreFoundWithTheirTimes) {
    const time_t kernel = kernelStart();
    ASSERT_GT(kernel, 0);
    for (const Earlier& e : startedBefore(kernel, ::time(nullptr))) {
        EXPECT_FALSE(e.name.empty());
        EXPECT_NE(e.name, "getty");
        EXPECT_NE(e.name, "daemon");
        EXPECT_GE(e.after_s, 0);
    }
}

TEST(ReadAhead, TheListIsReadBackAsWrittenAndWrongLinesAreLeftOut) {
    const std::vector<Listed> list{{"/usr/lib/libc++.so.1", 0}, {"/a path/with spaces.ttf", 2}};
    EXPECT_EQ(parseList(formatList(list)), list);
    EXPECT_EQ(parseList("0 /a\nnot a line\n1 relative/path\nx /b\n 5 /c\n123 /d\n2 /e"), (std::vector<Listed>{{"/a", 0}, {"/e", 2}}));
    EXPECT_TRUE(parseList("").empty());
}

TEST(ReadAhead, WhatAStartDidntUseIsKeptForTwoMoreStartsThenForgotten) {
    std::vector<Listed> list = merge({"/now1", "/now2", "/now1"}, {{"/old", 0}, {"/now2", 1}});
    EXPECT_EQ(list, (std::vector<Listed>{{"/now1", 0}, {"/now2", 0}, {"/old", 1}}));
    list = merge({"/now1"}, list);
    EXPECT_EQ(list, (std::vector<Listed>{{"/now1", 0}, {"/now2", 1}, {"/old", 2}}));
    list = merge({"/now1"}, list);
    EXPECT_EQ(list, (std::vector<Listed>{{"/now1", 0}, {"/now2", 2}}));
    std::vector<std::string> many;
    for (int i = 0; i < 3000; ++i) many.push_back("/f" + std::to_string(i));
    EXPECT_EQ(merge(many, {}).size(), kMostListed);
}

TEST(ReadAhead, OnlyProgramsLibrariesAndFontsOfAProcessAreListed) {
    EXPECT_TRUE(isFont("/usr/local/share/fonts/noto/NotoSans-Regular.ttf"));
    EXPECT_TRUE(isFont("/home/a/.cache/fontconfig/0123-le64.cache-9"));
    EXPECT_FALSE(isFont("/home/a/Pictures/holiday.jpg"));
    const auto mine = mappedBy(::getpid());
    ASSERT_FALSE(mine.empty());
    EXPECT_TRUE(std::ranges::any_of(mine, [](const std::string& f) { return f.find("libc.so") != std::string::npos; }));
    EXPECT_TRUE(std::ranges::any_of(mine, [](const std::string& f) { return f.find("start_up_test") != std::string::npos; }));
    for (const std::string& f : mine) EXPECT_EQ(f[0], '/');
    EXPECT_TRUE(mappedBy(-5).empty());
    const auto family = withChildren(::getpid());
    ASSERT_FALSE(family.empty());
    EXPECT_EQ(family[0], ::getpid());
}

struct Folder {
    std::filesystem::path at = std::filesystem::temp_directory_path() / ("start-up-test-" + std::to_string(::getpid()));
    Folder() { std::filesystem::create_directories(at); }
    ~Folder() { std::error_code ec; std::filesystem::remove_all(at, ec); }
    std::string file(const char* name, std::size_t bytes) const {
        std::ofstream(at / name, std::ios::binary) << std::string(bytes, 'x');
        return (at / name).string();
    }
};

TEST(ReadAhead, FilesAreReadThroughButNoPipeNoneTooBigAndNotTooMuch) {
    Folder d;
    const std::string a = d.file("a", 3000), b = d.file("b", 5000), big = d.file("big", 70000);
    const std::string pipe = (d.at / "pipe").string(), link = (d.at / "link").string();
    ASSERT_EQ(::mkfifo(pipe.c_str(), 0600), 0);
    ASSERT_EQ(::symlink(a.c_str(), link.c_str()), 0);
    const std::atomic<bool> go{false}, stop{true};
    const std::vector<Listed> list{{a, 0}, {pipe, 0}, {"/there/is/no/such", 0}, {link, 0}, {big, 0}, {b, 1}};
    EXPECT_EQ(readAhead(list, go, 60000), (Read{2, 8000}));
    EXPECT_EQ(readAhead(list, go, 60000, 2000), (Read{1, 3000}));     // (enough after the first)
    EXPECT_EQ(readAhead(list, stop), (Read{}));
}

TEST(ReadAhead, WhatOnlyADebuggerReadsIsLeftOut) {
    Folder d;
    Elf64_Ehdr head{};
    std::memcpy(head.e_ident, ELFMAG, SELFMAG);
    head.e_ident[EI_CLASS] = ELFCLASS64;
    head.e_phoff = sizeof head;
    head.e_phentsize = sizeof(Elf64_Phdr);
    head.e_phnum = 3;
    Elf64_Phdr parts[3]{};
    parts[0].p_type = PT_LOAD; parts[0].p_offset = 0;    parts[0].p_filesz = 1000;
    parts[1].p_type = PT_LOAD; parts[1].p_offset = 2000; parts[1].p_filesz = 3000;
    parts[2].p_type = PT_NOTE; parts[2].p_offset = 8000; parts[2].p_filesz = 100;
    const auto file = [&](const char* name) {
        std::string s(90000, 'x');
        std::memcpy(s.data(), &head, sizeof head);
        std::memcpy(s.data() + sizeof head, parts, sizeof parts);
        const std::string path = (d.at / name).string();
        std::ofstream(path, std::ios::binary) << s;
        return path;
    };
    const std::atomic<bool> go{false};
    EXPECT_EQ(readAhead({{file("program"), 0}}, go, 60000), (Read{1, 5000}));    // (and it isn't too big for that)
    // One that says it loads more than it has, or has its parts elsewhere: all of it, as any file.
    parts[1].p_filesz = ~0ull;
    EXPECT_EQ(readAhead({{file("lies"), 0}}, go), (Read{1, 90000}));
    parts[1].p_filesz = 3000;
    head.e_phoff = ~0ull - 8;
    EXPECT_EQ(readAhead({{file("elsewhere"), 0}}, go), (Read{1, 90000}));
    head.e_phoff = sizeof head;
    head.e_phnum = 0;
    EXPECT_EQ(readAhead({{file("nothing loaded"), 0}}, go), (Read{1, 90000}));
}

TEST(ReadAhead, AStartsFilesAreWrittenAndTheNextStartAddsToThem) {
    Folder d;
    const std::string path = (d.at / "start-files").string();
    ASSERT_TRUE(writeList(path, {{"/gone/since", 0}}));
    std::vector<std::string> seen;
    const std::size_t n = record(path, ::getpid(), seen);
    EXPECT_EQ(n, seen.size());
    ASSERT_GT(n, 1u);
    const auto list = parseList(slurp(path));
    ASSERT_EQ(list.size(), n + 1);
    EXPECT_EQ(list[0], (Listed{seen[0], 0}));
    EXPECT_EQ(list.back(), (Listed{"/gone/since", 1}));
    EXPECT_FALSE(std::filesystem::exists(path + ".new"));
    EXPECT_EQ(record(path, ::getpid(), seen), n);                  // (again in the same start: nothing twice)
    EXPECT_EQ(parseList(slurp(path)).size(), n + 1);
    EXPECT_FALSE(writeList("/there/is/no/such/folder/list", list));
}

}  // namespace
}  // namespace fbx::xserver::startup
