// Tests for MimeService — extension→MIME mapping and handler registry.
// Tests mimeFromExtension() (pure table lookup) and empty-registry behavior
// of defaultHandler() / allHandlers().  No IpcSocket or filesystem I/O.

#include "xserver/mime_service.h"
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage&) {} }   // (the configuration tells the shell)

namespace fbx::xserver::testing {

// What's chosen is kept in the settings: a home folder of the tests' own, before any is read.
struct OwnHome {
    std::string at = (std::filesystem::temp_directory_path() / ("fbx-mime-home-" + std::to_string(::getpid()))).string();
    OwnHome() { std::filesystem::create_directories(at); ::setenv("HOME", at.c_str(), 1); ::unsetenv("XDG_CONFIG_HOME"); }
    ~OwnHome() { std::error_code ec; std::filesystem::remove_all(at, ec); }
};
const OwnHome g_own_home;

// ── mimeFromExtension ─────────────────────────────────────────────────────────

TEST(MimeServiceTest, TextExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".txt"),  "text/plain");
    EXPECT_EQ(MimeService::mimeFromExtension(".md"),   "text/markdown");
    EXPECT_EQ(MimeService::mimeFromExtension(".html"), "text/html");
    EXPECT_EQ(MimeService::mimeFromExtension(".htm"),  "text/html");
    EXPECT_EQ(MimeService::mimeFromExtension(".css"),  "text/css");
    EXPECT_EQ(MimeService::mimeFromExtension(".js"),   "text/javascript");
}

TEST(MimeServiceTest, ImageExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".png"),  "image/png");
    EXPECT_EQ(MimeService::mimeFromExtension(".jpg"),  "image/jpeg");
    EXPECT_EQ(MimeService::mimeFromExtension(".jpeg"), "image/jpeg");
    EXPECT_EQ(MimeService::mimeFromExtension(".gif"),  "image/gif");
    EXPECT_EQ(MimeService::mimeFromExtension(".webp"), "image/webp");
    EXPECT_EQ(MimeService::mimeFromExtension(".svg"),  "image/svg+xml");
}

TEST(MimeServiceTest, VideoExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".mp4"),  "video/mp4");
    EXPECT_EQ(MimeService::mimeFromExtension(".mkv"),  "video/x-matroska");
    EXPECT_EQ(MimeService::mimeFromExtension(".webm"), "video/webm");
}

TEST(MimeServiceTest, AudioExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".mp3"),  "audio/mpeg");
    EXPECT_EQ(MimeService::mimeFromExtension(".ogg"),  "audio/ogg");
    EXPECT_EQ(MimeService::mimeFromExtension(".wav"),  "audio/wav");
    EXPECT_EQ(MimeService::mimeFromExtension(".flac"), "audio/flac");
}

TEST(MimeServiceTest, ArchiveExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".zip"),  "application/zip");
    EXPECT_EQ(MimeService::mimeFromExtension(".tar"),  "application/x-tar");
    EXPECT_EQ(MimeService::mimeFromExtension(".gz"),   "application/gzip");
    EXPECT_EQ(MimeService::mimeFromExtension(".bz2"),  "application/x-bzip2");
    EXPECT_EQ(MimeService::mimeFromExtension(".xz"),   "application/x-xz");
}

TEST(MimeServiceTest, CodeExtensions) {
    EXPECT_EQ(MimeService::mimeFromExtension(".cc"),   "text/x-c++");
    EXPECT_EQ(MimeService::mimeFromExtension(".cpp"),  "text/x-c++");
    EXPECT_EQ(MimeService::mimeFromExtension(".hpp"),  "text/x-c++");
    EXPECT_EQ(MimeService::mimeFromExtension(".c"),    "text/x-c");
    EXPECT_EQ(MimeService::mimeFromExtension(".h"),    "text/x-c");
    EXPECT_EQ(MimeService::mimeFromExtension(".py"),   "text/x-python");
    EXPECT_EQ(MimeService::mimeFromExtension(".rs"),   "text/x-rust");
}

TEST(MimeServiceTest, PdfExtension) {
    EXPECT_EQ(MimeService::mimeFromExtension(".pdf"), "application/pdf");
}

TEST(MimeServiceTest, JsonExtension) {
    EXPECT_EQ(MimeService::mimeFromExtension(".json"), "application/json");
}

TEST(MimeServiceTest, UnknownExtensionFallback) {
    EXPECT_EQ(MimeService::mimeFromExtension(".xyz"),     "application/octet-stream");
    EXPECT_EQ(MimeService::mimeFromExtension(".unknown"), "application/octet-stream");
    EXPECT_EQ(MimeService::mimeFromExtension(""),         "application/octet-stream");
}

TEST(MimeServiceTest, ExtensionIsCaseInsensitive) {
    EXPECT_EQ(MimeService::mimeFromExtension(".PNG"),  "image/png");
    EXPECT_EQ(MimeService::mimeFromExtension(".JPG"),  "image/jpeg");
    EXPECT_EQ(MimeService::mimeFromExtension(".TXT"),  "text/plain");
    EXPECT_EQ(MimeService::mimeFromExtension(".MP3"),  "audio/mpeg");
}

TEST(MimeServiceTest, MixedCaseExtension) {
    EXPECT_EQ(MimeService::mimeFromExtension(".Png"),  "image/png");
    EXPECT_EQ(MimeService::mimeFromExtension(".mD"),   "text/markdown");
}

// ── defaultHandler / allHandlers (empty registry) ────────────────────────────

TEST(MimeServiceTest, DefaultHandlerEmptyRegistryReturnsEmpty) {
    // Before loadFromAppsDir() is called, the registry is empty.
    EXPECT_EQ(MimeService::defaultHandler("image/png"), "");
    EXPECT_EQ(MimeService::defaultHandler("text/plain"), "");
    EXPECT_EQ(MimeService::defaultHandler("unknown/type"), "");
}

TEST(MimeServiceTest, AllHandlersEmptyRegistryReturnsEmpty) {
    EXPECT_TRUE(MimeService::allHandlers("image/png").empty());
    EXPECT_TRUE(MimeService::allHandlers("video/mp4").empty());
}

// ── loadFromAppsDir with non-existent directory ───────────────────────────────

TEST(MimeServiceTest, LoadFromNonExistentDirDoesNotCrash) {
    // Should silently no-op rather than throw.
    EXPECT_NO_FATAL_FAILURE(
        MimeService::loadFromAppsDir("/nonexistent/path/to/apps")
    );
}

// ── loadInBackground: read beside the desktop's start, waited for by whoever asks ──

TEST(MimeServiceTest, LoadedInTheBackgroundItsThereWhenAsked) {
    namespace fs = std::filesystem;
    const fs::path top = fs::temp_directory_path() / ("fbx-mime-test-" + std::to_string(::getpid()));
    const auto app = [&](const char* dir, const char* folder, const char* id, const char* name, const char* program) {
        fs::create_directories(top / dir / folder);
        std::ofstream(top / dir / folder / "manifest.json")
            << "{\"identifier\": \"" << id << "\", \"name\": \"" << name << "\", \"executable\": \"bin/" << program
            << "\", \"mime_types\": [\"application/x-fbx-test\"]}";
    };
    for (int i = 0; i < 40; ++i) {                     // (enough of them that the reading takes a moment)
        const std::string n = std::to_string(i);
        app("system", ("App" + n + ".xapp").c_str(), ("com.example.app" + n).c_str(), ("App " + n).c_str(), ("app" + n).c_str());
    }
    app("user", "Mine.xapp", "com.example.mine", "Mine", "mine");
    fs::create_directories(top / "system" / "NotAnApp");

    MimeService::loadInBackground({(top / "system").string(), (top / "user").string(), "/nonexistent/apps"});
    // Asked at once: the answer is the whole of it, both folders'.
    const auto all = MimeService::allHandlers("application/x-fbx-test");
    EXPECT_EQ(all.size(), 41u);
    EXPECT_EQ(all.back(), "com.example.mine") << "the folders in their order: the system's, then the person's";
    EXPECT_EQ(MimeService::appName("com.example.app7"), "App 7");
    EXPECT_EQ(MimeService::nameOfProgram("mine"), "Mine");
    EXPECT_FALSE(MimeService::defaultHandler("application/x-fbx-test").empty());

    // Read again in the ordinary way (as after an app is installed): nothing twice.
    MimeService::loadFromAppsDir((top / "user").string());
    EXPECT_EQ(MimeService::allHandlers("application/x-fbx-test").size(), 41u);
    // And in the background a second time, and at once a third: each waits for the one before.
    MimeService::loadInBackground({(top / "system").string()});
    MimeService::loadInBackground({(top / "user").string()});
    EXPECT_EQ(MimeService::allHandlers("application/x-fbx-test").size(), 41u);
    fs::remove_all(top);
}

// Every kind of text opens with what opens plain text, after an app of its own; a name with no
// ending can be text; and an app that's uninstalled opens nothing any more.
TEST(MimeServiceTest, TextOfEveryKindAndAnAppThatIsGone) {
    namespace fs = std::filesystem;
    const fs::path top = fs::temp_directory_path() / ("fbx-mime-text-" + std::to_string(::getpid()));
    const auto app = [&](const char* id, const char* types) {
        fs::create_directories(top / (std::string(id) + ".xapp"));
        std::ofstream(top / (std::string(id) + ".xapp") / "manifest.json")
            << "{\"identifier\": \"" << id << "\", \"name\": \"" << id << "\", \"executable\": \"run\", \"mime_types\": [" << types << "]}";
    };
    app("com.freebsdx.texteditor", "\"text/plain\"");
    app("com.freebsdx.calendar", "\"text/calendar\"");
    app("com.freebsdx.imageviewer", "\"image/png\", \"image/tiff\"");
    app("com.example.sheets", "\"text/csv\", \"image/png\"");
    MimeService::loadFromAppsDir(top.string());
    const auto opens = [](const char* name) { return MimeService::defaultHandler(MimeService::mimeFromName(name)); };
    for (const char* name : {"a.txt", "/x/a.log", "a.yaml", "A.CSV", "a.java", "a.toml", "README", "/home/x/.zshrc", "Makefile"})
        EXPECT_EQ(opens(name), "com.freebsdx.texteditor") << name;
    EXPECT_EQ(opens("a.ics"), "com.freebsdx.calendar");
    EXPECT_EQ(MimeService::allHandlers("text/calendar").size(), 2u);
    EXPECT_EQ(opens("a.TIF"), "com.freebsdx.imageviewer");
    EXPECT_EQ(opens("program"), "");
    EXPECT_EQ(opens("/a.dir/program"), "");

    // Chosen for one kind; then it's uninstalled: the ones there are again.
    EXPECT_TRUE(MimeService::setDefault("text/csv", "com.example.sheets"));
    EXPECT_EQ(opens("a.csv"), "com.example.sheets");
    MimeService::forget("com.example.sheets");
    EXPECT_EQ(opens("a.csv"), "com.freebsdx.texteditor");
    EXPECT_EQ(MimeService::allHandlers("image/png").size(), 1u);
    fs::remove_all(top);
}

} // namespace fbx::xserver::testing
