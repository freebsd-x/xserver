// com.freebsdx.Files as the Files app uses it, over a socket: lists, questions, a
// stop, a window closed halfway. HOME is a folder made for it.
#include "xserver/file_ops.h"
#include "xserver/archive_ops.h"
#include "xserver/files_service.h"
#include "xserver/firewall_service.h"
#include "xserver/ipc_socket.h"
#include <gtest/gtest.h>
#include <chrono>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace fbx;
using namespace fbx::shared;
using namespace fbx::xserver;
// (The one that's got from the updater: pkgupdates_service.cc.)
namespace fbx::xserver { int shareHelper(bool, std::string&) { return ENOENT; } bool FirewallService::on() { return false; } }

namespace fs = std::filesystem;

namespace {

struct Window {
    std::shared_ptr<IpcSocket> server;
    std::unique_ptr<IpcSocket> app;
    uint32_t next = 1;

    Window() {
        int p[2];
        EXPECT_EQ(0, ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p));
        ::fcntl(p[0], F_SETFL, O_NONBLOCK);             // as the compositor's end is
        server = std::make_shared<IpcSocket>(UniqueFd(p[0]));
        app = std::make_unique<IpcSocket>(UniqueFd(p[1]));
    }
    struct Got { XBusMessage m{}; std::string data; bool any = false; };
    std::deque<Got> early;
    Got read(int ms = 5000) {
        Got g;
        pollfd f{app->fd(), POLLIN, 0};
        if (::poll(&f, 1, ms) <= 0) return g;
        auto r = app->receiveMessage();
        if (!r || r->first.size() < sizeof(g.m)) return g;
        std::memcpy(&g.m, r->first.data(), sizeof(g.m));
        g.any = true;
        struct stat st{};
        if (r->second.isValid() && ::fstat(r->second.get(), &st) == 0) {
            g.data.resize(static_cast<size_t>(st.st_size));
            (void)!::pread(r->second.get(), g.data.data(), g.data.size(), 0);
        }
        return g;
    }
    static UniqueFd memory(const std::vector<std::string>& texts) {
        std::string all;
        for (const auto& t : texts) all.append(t.c_str(), t.size() + 1);
        UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
        (void)!::ftruncate(fd.get(), static_cast<off_t>(all.size()));
        (void)!::pwrite(fd.get(), all.data(), all.size(), 0);
        return fd;
    }
    template <typename T>
    void send(FilesOpcode op, const T& payload, int fd = -1) {
        XBusMessage m{};
        m.transaction_id_ = next++;
        std::strcpy(m.service_name_, "com.freebsdx.Files");
        m.opcode_ = static_cast<uint32_t>(op);
        std::memcpy(m.payload_, &payload, sizeof(payload));
        FilesService::handleMessage(m, server, fd);
    }
    // The answer, whatever events come before it: event() has those.
    template <typename T>
    std::pair<FilesReply, std::string> ask(FilesOpcode op, const T& payload, const std::vector<std::string>& with = {}) {
        const UniqueFd fd = with.empty() ? UniqueFd{} : memory(with);
        send(op, payload, fd.get());
        for (;;) {
            const Got g = read();
            EXPECT_TRUE(g.any) << "no answer";
            if (g.any && g.m.transaction_id_ == 0) { early.push_back(g); continue; }
            FilesReply r{};
            std::memcpy(&r, g.m.payload_, sizeof(r));
            return {r, g.data};
        }
    }
    FilesEvent event(FilesEventKind kind) {
        for (;;) {
            Got g;
            if (early.empty()) g = read();
            else { g = std::move(early.front()); early.pop_front(); }
            FilesEvent e{};
            EXPECT_TRUE(g.any) << "no event";
            if (!g.any) return e;
            std::memcpy(&e, g.m.payload_, sizeof(e));
            if (g.m.transaction_id_ == 0 && e.kind_ == kind) return e;
        }
    }
};

class FilesServiceTest : public ::testing::Test {
protected:
    std::string home, was;
    void SetUp() override {
        std::string p = "/tmp/fbx-files-svc-XXXXXX";
        ASSERT_TRUE(::mkdtemp(p.data()));
        home = fs::canonical(p).string();
        was = std::getenv("HOME") ? std::getenv("HOME") : "";
        ::setenv("HOME", home.c_str(), 1);
    }
    void TearDown() override {
        FilesService::stopAll();
        ::setenv("HOME", was.c_str(), 1);
        fs::remove_all(home);
    }
    void write(const std::string& p, const std::string& text) {
        fs::create_directories(fs::path(home + "/" + p).parent_path());
        std::ofstream(home + "/" + p) << text;
    }
    std::string read(const std::string& p) {
        std::ifstream in(home + "/" + p);
        std::stringstream s;
        s << in.rdbuf();
        return s.str();
    }
    static long count(const std::string& d) { return std::distance(fs::directory_iterator(d), fs::directory_iterator{}); }
};

}  // namespace

TEST_F(FilesServiceTest, ListsALongFolder) {
    for (int i = 0; i < 3000; ++i) std::ofstream(home + "/" + std::string(200, 'n') + std::to_string(i));
    Window w;
    const auto [r, data] = w.ask(FilesOpcode::List, 0u, {home});
    EXPECT_EQ(0, r.error_);
    EXPECT_EQ(3000u, r.count_);
    size_t at = 0, n = 0;
    while (at + sizeof(FilesEntry) < data.size()) {
        at += sizeof(FilesEntry);
        EXPECT_GE(std::strlen(data.c_str() + at), 201u);          // whole names
        for (int k = 0; k < 3; ++k) at = data.find('\0', at) + 1;
        ++n;
    }
    EXPECT_EQ(3000u, n);
    // The rest of the computer: looked at by one who administers it, and by nobody else.
    const auto etc = w.ask(FilesOpcode::List, 0u, {"/etc"}).first;
    if (fbx::xserver::fileops::administers()) {
        EXPECT_EQ(0, etc.error_);
        std::string name = "x";
        EXPECT_EQ(EROFS, w.ask(FilesOpcode::NewFolder, 0u, {"/etc", name}).first.error_);
    } else {
        EXPECT_EQ(EACCES, etc.error_);
        EXPECT_STREQ("Files can look in your home folder, /tmp, snapshots and drives.", etc.text_);
    }
}

TEST_F(FilesServiceTest, AQuestionAndItsAnswer) {
    write("a", "new");
    write("b", "new b");
    write("to/a", "old");
    write("to/b", "old b");
    Window w;
    const auto [r, _] = w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Copy}, {home + "/to", home + "/a", home + "/b"});
    ASSERT_EQ(0, r.error_);
    EXPECT_STREQ("a", w.event(FilesEventKind::Question).text_);
    EXPECT_EQ(EBUSY, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Empty}).first.error_);       // one at a time
    Window other;                                                                                // whose job it isn't
    EXPECT_EQ(ENOENT, other.ask(FilesOpcode::Answer, FilesAnswer{r.job_, 1, 0}).first.error_);
    EXPECT_EQ(ENOENT, w.ask(FilesOpcode::Answer, FilesAnswer{r.job_, 9, 0}).first.error_);
    EXPECT_EQ(0, w.ask(FilesOpcode::Answer, FilesAnswer{r.job_, 2, 1}).first.error_);            // keep both, for all
    const auto done = w.event(FilesEventKind::Done);
    EXPECT_STREQ("2 items copied.", done.text_);
    EXPECT_EQ("old", read("to/a"));
    EXPECT_EQ("new", read("to/a (2)"));
    EXPECT_EQ("new b", read("to/b (2)"));
}

TEST_F(FilesServiceTest, StoppedAndClosed) {
    write("a", "new");
    write("to/a", "old");
    Window w;
    auto job = w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Copy}, {home + "/to", home + "/a"}).first.job_;
    (void)w.event(FilesEventKind::Question);
    EXPECT_EQ(0, w.ask(FilesOpcode::Cancel, FilesAnswer{job, 0, 0}).first.error_);
    EXPECT_STREQ("Stopped.", w.event(FilesEventKind::Done).text_);
    EXPECT_EQ(1, count(home + "/to"));
    EXPECT_EQ(0, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Copy}, {home + "/to", home + "/a"}).first.error_);
    (void)w.event(FilesEventKind::Question);
    FilesService::onClientDisconnect(w.server);                                                  // the window's gone
    w.server.reset();
    FilesService::stopAll();
    EXPECT_EQ("old", read("to/a"));
    EXPECT_EQ(1, count(home + "/to"));
}

TEST_F(FilesServiceTest, HeldForAnyWindow) {
    write("a", "a");
    fs::create_directories(home + "/to");
    Window one, two;
    EXPECT_EQ(0, one.ask(FilesOpcode::Hold, FilesJob{FilesVerb::Move}, {home + "/a"}).first.error_);
    const auto [r, data] = two.ask(FilesOpcode::Held, 0u);
    EXPECT_EQ(static_cast<uint32_t>(FilesVerb::Move), r.job_);
    EXPECT_STREQ((home + "/a").c_str(), data.c_str());
    EXPECT_EQ(0, two.ask(FilesOpcode::Start, FilesJob{FilesVerb::Move}, {home + "/to", data.c_str()}).first.error_);
    EXPECT_STREQ("1 item moved.", two.event(FilesEventKind::Done).text_);
    EXPECT_EQ("a", read("to/a"));
    EXPECT_EQ(0u, one.ask(FilesOpcode::Held, 0u).first.count_);                                  // it's been moved
}

TEST_F(FilesServiceTest, EachWindowUndoesItsOwn) {
    write("a", "a");
    write("b", "b");
    Window one, two;
    EXPECT_EQ(0, one.ask(FilesOpcode::Rename, 0u, {home + "/a", "c"}).first.error_);
    EXPECT_EQ(0, two.ask(FilesOpcode::Start, FilesJob{FilesVerb::Trash}, {home + "/b"}).first.error_);
    const FilesEvent gone = two.event(FilesEventKind::Done);
    EXPECT_EQ(1u, gone.folder_);
    EXPECT_FALSE(fs::exists(home + "/b"));
    auto undo = [](Window& w) {
        EXPECT_EQ(0, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Undo}).first.error_);
        return w.event(FilesEventKind::Done);
    };
    const FilesEvent r = undo(one);
    EXPECT_STREQ("Undone: it has its old name again.", r.text_);
    EXPECT_EQ(0u, r.folder_);
    EXPECT_EQ("a", read("a"));
    EXPECT_FALSE(fs::exists(home + "/b"));
    EXPECT_STREQ("There's nothing to undo.", undo(one).text_);
    write("b", "another");                                                                       // in its place: it can be tried again
    EXPECT_EQ(1u, undo(two).folder_);
    EXPECT_EQ("another", read("b"));
    fs::remove(home + "/b");
    EXPECT_STREQ("Undone: 1 item put back.", undo(two).text_);
    EXPECT_EQ("b", read("b"));
    // Emptying the Trash can't be undone, nor what was before it.
    EXPECT_EQ(0, two.ask(FilesOpcode::Start, FilesJob{FilesVerb::Trash}, {home + "/b"}).first.error_);
    (void)two.event(FilesEventKind::Done);
    EXPECT_EQ(0, two.ask(FilesOpcode::Start, FilesJob{FilesVerb::Empty}).first.error_);
    (void)two.event(FilesEventKind::Done);
    EXPECT_STREQ("There's nothing to undo.", undo(two).text_);
}

TEST_F(FilesServiceTest, HiddenNamesWhenAsked) {
    write(".secret", "");
    write("plain", "");
    Window w;
    EXPECT_EQ(1u, w.ask(FilesOpcode::List, FilesList{0}, {home}).first.count_);
    EXPECT_EQ(2u, w.ask(FilesOpcode::List, FilesList{1}, {home}).first.count_);
}

TEST_F(FilesServiceTest, PacksListsAndUnpacks) {
    if (!std::getenv("XARCHIVE")) GTEST_SKIP() << "XARCHIVE names the reader";
    archiveops::setReader(std::getenv("XARCHIVE"));
    Window w;
    write("in/a", "one");
    write("in/b", "two");
    fs::create_directories(home + "/to");
    EXPECT_EQ(0, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Pack}, {home + "/x.zip", home + "/in"}).first.error_);
    EXPECT_STREQ("Packed.", w.event(FilesEventKind::Done).text_);
    const auto [r, data] = w.ask(FilesOpcode::ArchiveList, 0u, {home + "/x.zip", ""});
    EXPECT_EQ(0, r.error_);
    EXPECT_EQ(3u, r.count_);
    EXPECT_NE(std::string::npos, data.find("in/b"));
    EXPECT_EQ(0, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Unpack}, {home + "/x.zip", home + "/to", "", "in/b"}).first.error_);
    const FilesEvent e = w.event(FilesEventKind::Done);
    EXPECT_STREQ("Extracted.", e.text_);
    EXPECT_EQ(1u, e.folder_) << "can be undone";
    EXPECT_EQ("two", read("to/b"));
    write("not.zip", "a letter");
    const auto bad = w.ask(FilesOpcode::ArchiveList, 0u, {home + "/not.zip", ""}).first;
    EXPECT_EQ(EFTYPE, bad.error_);
    EXPECT_STREQ("It isn't an archive that can be opened here.", bad.text_);
    EXPECT_EQ(EINVAL, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Unpack}, {home + "/x.zip", home + "/to"}).first.error_);
}

TEST_F(FilesServiceTest, NonsenseIsRefused) {
    Window w;
    EXPECT_EQ(EINVAL, w.ask(FilesOpcode::List, 0u).first.error_);                                // nothing came along
    int p[2];
    ASSERT_EQ(0, ::pipe(p));
    const auto t0 = std::chrono::steady_clock::now();
    w.send(FilesOpcode::List, 0u, p[0]);                                                         // a pipe nobody writes to
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
    EXPECT_TRUE(w.read().any);
    ::close(p[0]);
    ::close(p[1]);
    for (const uint32_t v : {0u, 10u, 99u})                                  // (9 is Erase)
        EXPECT_EQ(EINVAL, w.ask(FilesOpcode::Start, FilesJob{static_cast<FilesVerb>(v)}, {home, home}).first.error_);
    EXPECT_EQ(EINVAL, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Copy}, {home}).first.error_);
    EXPECT_EQ(EINVAL, w.ask(FilesOpcode::Hold, FilesJob{FilesVerb::Empty}, {home}).first.error_);
    EXPECT_EQ(EINVAL, w.ask(FilesOpcode::Rename, 0u, {home}).first.error_);
    EXPECT_EQ(EINVAL, w.ask(static_cast<FilesOpcode>(77), 0u).first.error_);
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    (void)!::ftruncate(fd.get(), 1);
    (void)!::pwrite(fd.get(), "x", 1, 0);
    w.send(FilesOpcode::List, 0u, fd.get());                                                     // no end to the text
    FilesReply r{};
    std::memcpy(&r, w.read().m.payload_, sizeof(r));
    EXPECT_EQ(EINVAL, r.error_);
}

TEST_F(FilesServiceTest, FoldersAndNames) {
    Window w;
    EXPECT_STREQ("New Folder", w.ask(FilesOpcode::NewFolder, 0u, {home, "New Folder"}).first.text_);
    EXPECT_STREQ("New Folder (2)", w.ask(FilesOpcode::NewFolder, 0u, {home, "New Folder"}).first.text_);
    EXPECT_EQ(EEXIST, w.ask(FilesOpcode::Rename, 0u, {home + "/New Folder", "New Folder (2)"}).first.error_);
    EXPECT_EQ(0, w.ask(FilesOpcode::Rename, 0u, {home + "/New Folder", "사진"}).first.error_);
    EXPECT_EQ(0, w.ask(FilesOpcode::Start, FilesJob{FilesVerb::Trash}, {home + "/사진"}).first.error_);
    EXPECT_STREQ("1 item moved to the Trash.", w.event(FilesEventKind::Done).text_);
    EXPECT_EQ(1u, w.ask(FilesOpcode::ListTrash, 0u).first.count_);
    EXPECT_EQ(0, w.ask(FilesOpcode::Places, 0u).first.error_);
}
