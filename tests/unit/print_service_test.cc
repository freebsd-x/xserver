// com.freebsdx.Print over a socket, with a stand-in for xprint and a printers file of its own: an app can't print
// unless the window was answered with Print, and then one document.
#include "xserver/config_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/notification_service.h"
#include "xserver/print_service.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"

#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>

using namespace fbx;
using namespace fbx::shared;
using namespace fbx::xserver;
namespace fs = std::filesystem;

namespace {
std::vector<PrintShow>           g_shown;
bool                             g_no_shell = false;
std::vector<NotificationPayload> g_notes;
std::map<std::string, std::string> g_config;
std::vector<std::pair<std::string, std::string>> g_root;      // what the root service was asked
std::vector<int> g_root_says;                                  // and its answers
}  // namespace

namespace fbx::xserver::compositor { bool g_headless = false; }

namespace fbx::xserver {
int runPrivilegedOp(std::string_view verb, std::string_view arg) noexcept {
    g_root.emplace_back(verb, arg);
    std::string real(arg);                                    // (the made-up printer's on this computer)
    if (const size_t at = real.find("127.0.0.1"); at != std::string::npos) real.replace(at, 9, "192.168.0.9");
    EXPECT_TRUE(privops::validateOp(verb, real)) << arg;
    if (g_root_says.empty()) return 0;
    const int r = g_root_says.front();
    g_root_says.erase(g_root_says.begin());
    return r;
}
bool SendToShell(const XBusMessage& m) {
    if (g_no_shell) return false;
    PrintShow s{};
    std::memcpy(&s, m.payload_, sizeof(s));
    g_shown.push_back(s);
    return true;
}
uint32_t NotificationService::post(NotificationPayload n, const std::string&, const std::string&) noexcept { g_notes.push_back(n); return 1; }
std::string ConfigService::get(const std::string& k, const std::string& d) noexcept { return g_config.contains(k) ? g_config[k] : d; }
void ConfigService::set(const std::string& k, const std::string& v) noexcept { g_config[k] = v; }
}  // namespace fbx::xserver

namespace {

using Op = PrintSpoolerOpcode;

struct Client {
    std::shared_ptr<IpcSocket> server;
    std::unique_ptr<IpcSocket> app;
    explicit Client(bool shell = false) {
        int p[2];
        EXPECT_EQ(0, ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, p));
        ::fcntl(p[0], F_SETFL, O_NONBLOCK);
        server = std::make_shared<IpcSocket>(UniqueFd(p[0]));
        server->setTrusted(shell);
        app = std::make_unique<IpcSocket>(UniqueFd(p[1]));
    }
    template <typename T>
    void send(Op op, const T& payload, UniqueFd fd = {}, bool focus = true) {
        XBusMessage m{};
        m.transaction_id_ = 7;
        m.opcode_ = static_cast<uint32_t>(op);
        std::memcpy(m.payload_, &payload, sizeof(payload));
        PrintService::ProcessMessage(server, m, &fd, focus, "Notes");
    }
    template <typename T>
    bool read(T& out, int ms = 5000) {
        pollfd f{app->fd(), POLLIN, 0};
        if (::poll(&f, 1, ms) <= 0) return false;
        auto r = app->receiveMessage();
        if (!r || r->first.size() < sizeof(XBusMessage)) return false;
        XBusMessage m{};
        std::memcpy(&m, r->first.data(), sizeof(m));
        EXPECT_EQ(m.transaction_id_, 7u);
        std::memcpy(&out, m.payload_, sizeof(out));
        return true;
    }
    void ask(const char* title, bool own_pages = false) {
        PrintAsk a{};
        std::strncpy(a.title_, title, sizeof(a.title_) - 1);
        a.own_pages_ = own_pages;
        send(Op::Ask, a);
    }
};

UniqueFd memory(const std::string& s) {
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    (void)!::ftruncate(fd.get(), static_cast<off_t>(s.size()));
    (void)!::pwrite(fd.get(), s.data(), s.size(), 0);
    return fd;
}

struct PrintServiceTest : testing::Test {
    fs::path dir;
    Client shell{true};

    void SetUp() override {
        g_shown.clear(); g_notes.clear(); g_config.clear(); g_no_shell = false;
        char t[] = "/tmp/print-test-XXXXXX";
        dir = ::mkdtemp(t);
        // Hall doesn't answer; Desk takes what it's given, as job 42, and has done it when asked.
        xprint("echo 'job 42'");
        std::ofstream(dir / "printers") << "Desk\tipp://192.168.0.9:631/ipp/print\tThe desk one\tRoom 1\n"
                                           "Hall\tipp://192.168.0.10:631/hall\tHall\t\n"
                                           "bad name\tipp://192.168.0.11:631/x\tleft out\t\n";
        PrintService::useProgram((dir / "xprint").string());
        PrintService::useList((dir / "printers").string());
        // Its own temporary folder: whether the document's copy is gone is checked
        // there (in /tmp, other tests' and the desktop's prints showed up).
        fs::create_directory(dir / "tmp");
        ::setenv("TMPDIR", (dir / "tmp").c_str(), 1);
    }
    void TearDown() override { ::unsetenv("TMPDIR"); fs::remove_all(dir); }
    void tool(const char* name, const std::string& body) {
        std::ofstream(dir / name) << "#!/bin/sh\n" << body << "\n";
        fs::permissions(dir / name, fs::perms::owner_all);
    }
    // The stand-in: `printing` is what it does with "print" once it has written down how it was run.
    void xprint(const std::string& printing, const std::string& state = "echo 'state 3'") {
        tool("xprint", "case \"$1\" in\n"
                       "state) case \"$2\" in *hall*) echo 'failed no route to host'; exit 2;; esac; " + state + ";;\n"
                       "print) printf '%s\\n' \"$@\" > " + dir.string() + "/args; cp \"$3\" " + dir.string() + "/doc; " + printing + ";;\n"
                       "job) echo 'state 9';;\nesac");
    }
    PrintAnswer yes(const char* printer) {
        PrintAnswer a{};
        a.id_ = g_shown.back().id_;
        a.print_ = 1;
        std::strncpy(a.printer_, printer, sizeof(a.printer_) - 1);
        a.copies_ = 1;
        a.paper_ = 1;
        return a;
    }
    std::string slurp(const char* name) {
        std::ifstream f(dir / name);
        std::stringstream s;
        s << f.rdbuf();
        return s.str();
    }
    bool noted(const std::string& what, int tries = 100) {
        for (int i = 0; i < tries; ++i) {
            PrintService::poll();
            for (const auto& n : g_notes)
                if ((std::string(n.title_) + " | " + n.message_).find(what) != std::string::npos) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }
};

TEST_F(PrintServiceTest, PrintsWhatWasAnswered) {
    Client app;
    app.ask("memo; rm -rf.txt");
    ASSERT_EQ(g_shown.size(), 1u);
    EXPECT_STREQ(g_shown[0].app_, "Notes");
    EXPECT_STREQ(g_shown[0].title_, "memo; rm -rf.txt");
    EXPECT_EQ(g_shown[0].paper_, 1u);                // A4, the first time
    EXPECT_STREQ(g_shown[0].printer_, "?");
    PrintChoice c{};
    EXPECT_FALSE(app.read(c, 50));                   // no answer before the user's
    auto a = yes("Desk");
    a.copies_ = 3; a.from_ = 2; a.to_ = 4; a.paper_ = 3; a.color_ = 1; a.duplex_ = 1;
    shell.send(Op::Answer, a);
    ASSERT_TRUE(app.read(c));
    EXPECT_EQ(c.print_, 1u); EXPECT_EQ(c.save_, 0u); EXPECT_EQ(c.paper_, 3u); EXPECT_EQ(c.from_, 2u); EXPECT_EQ(c.to_, 4u);
    app.send(Op::Submit, PrintSubmit{c.ticket_}, memory("%PDF-1.5 the document"));
    PrintResponse r{};
    ASSERT_TRUE(app.read(r));
    EXPECT_EQ(r.success_, 1u);
    ASSERT_TRUE(noted("Printing | “memo; rm -rf.txt” on The desk one"));
    EXPECT_EQ(slurp("doc"), "%PDF-1.5 the document");
    const std::string args = slurp("args");
    EXPECT_TRUE(args.starts_with("print\nipp://192.168.0.9:631/ipp/print\n")) << args;
    for (const char* want : {"\n--copies\n3\n", "\n--title\nmemo; rm -rf.txt\n", "\n--paper\n3\n", "\n--sides\ntwo-sided-long-edge\n", "\n--mono\n"})
        EXPECT_NE(args.find(want), std::string::npos) << want << args;
    // (the app didn't make its own pages: all of them, as they are)
    EXPECT_EQ(args.find("\n--pages\n"), std::string::npos) << args;
    EXPECT_EQ(args.find("\n--fit\n"), std::string::npos) << args;
    for (const auto& f : fs::directory_iterator(dir / "tmp")) EXPECT_FALSE(f.path().filename().string().starts_with("fbx-print-")) << f.path();
    // The same ticket again, and one made up.
    app.send(Op::Submit, PrintSubmit{c.ticket_}, memory("%PDF-again"));
    ASSERT_TRUE(app.read(r));
    EXPECT_EQ(r.success_, 0u);
    // As it was left, the next time.
    app.ask("x");
    EXPECT_STREQ(g_shown.back().printer_, "Desk");
    EXPECT_EQ(g_shown.back().paper_, 3u); EXPECT_EQ(g_shown.back().color_, 1u); EXPECT_EQ(g_shown.back().duplex_, 1u);
    shell.send(Op::Answer, PrintAnswer{.id_ = g_shown.back().id_});
    ASSERT_TRUE(app.read(c));
    EXPECT_EQ(c.print_, 0u);
    EXPECT_EQ(c.error_[0], '\0');
}

TEST_F(PrintServiceTest, NobodyPrintsUnasked) {
    Client app, other;
    PrintResponse r{};
    app.send(Op::Submit, PrintSubmit{1}, memory("%PDF-"));
    ASSERT_TRUE(app.read(r));
    EXPECT_EQ(r.success_, 0u);
    app.ask("mine");
    PrintChoice c{};
    app.send(Op::Answer, yes("Desk"));               // an app answering itself
    EXPECT_FALSE(app.read(c, 50));
    auto wrong = yes("Desk");
    wrong.id_ += 5;
    shell.send(Op::Answer, wrong);
    EXPECT_FALSE(app.read(c, 50));
    shell.send(Op::Answer, yes("Desk"));
    ASSERT_TRUE(app.read(c));
    other.send(Op::Submit, PrintSubmit{c.ticket_}, memory("%PDF-"));   // someone else's ticket
    ASSERT_TRUE(other.read(r));
    EXPECT_EQ(r.success_, 0u);
    // Not from behind another window, and one at a time.
    PrintAsk a{};
    other.send(Op::Ask, a, {}, false);
    ASSERT_TRUE(other.read(c));
    EXPECT_STREQ(c.error_, "its window isn't in front");
    other.ask("one");
    other.ask("two");
    ASSERT_TRUE(other.read(c));
    EXPECT_STREQ(c.error_, "another document is waiting");
    shell.send(Op::Answer, yes("Desk\ncheat"));
    ASSERT_TRUE(other.read(c));
    EXPECT_STREQ(c.error_, "that printer can't be used");
    EXPECT_EQ(slurp("args"), "");
}

TEST_F(PrintServiceTest, OneWindowAfterAnother) {
    auto gone = std::make_unique<Client>();
    Client second, third;
    gone->ask("first"); second.ask("second"); third.ask("third");
    EXPECT_EQ(g_shown.size(), 1u);
    gone.reset();
    PrintService::poll();                            // the first app was closed
    ASSERT_EQ(g_shown.size(), 2u);
    EXPECT_STREQ(g_shown[1].title_, "second");
    shell.send(Op::Answer, yes(""));                 // Save as PDF
    PrintChoice c{};
    ASSERT_TRUE(second.read(c));
    EXPECT_EQ(c.save_, 1u); EXPECT_EQ(c.ticket_, 0u);
    ASSERT_EQ(g_shown.size(), 3u);
    shell.send(Op::Answer, PrintAnswer{.id_ = g_shown.back().id_});
    ASSERT_TRUE(third.read(c));
    g_no_shell = true;
    third.ask("nobody there");
    ASSERT_TRUE(third.read(c));
    EXPECT_STREQ(c.error_, "the desktop can't show its print window");
}

TEST_F(PrintServiceTest, SaysWhatWentWrong) {
    Client app;
    auto send = [&](const std::string& doc, UniqueFd fd = {}) {
        app.ask("memo.txt", true);
        auto a = yes("Desk");
        a.from_ = 2;
        shell.send(Op::Answer, a);
        PrintChoice c{};
        ASSERT_TRUE(app.read(c));
        app.send(Op::Submit, PrintSubmit{c.ticket_}, fd ? std::move(fd) : memory(doc));
        PrintResponse r{};
        ASSERT_TRUE(app.read(r));
    };
    send("not a pdf");
    EXPECT_TRUE(noted("isn't a PDF"));
    send("");
    EXPECT_TRUE(noted("didn't arrive"));
    int p[2];
    ASSERT_EQ(0, ::pipe(p));
    g_notes.clear();
    send("", UniqueFd(p[0]));                        // (reading it would never end)
    EXPECT_TRUE(noted("didn't arrive"));
    ::close(p[1]);
    EXPECT_EQ(slurp("args"), "");
    xprint("echo 'failed media-empty: put paper in'; exit 1");
    send("%PDF-1.5");
    EXPECT_TRUE(noted("Couldn't print “memo.txt” | media-empty: put paper in"));
    EXPECT_NE(slurp("args").find("\n--pages\n2-2\n"), std::string::npos) << slurp("args");
    EXPECT_NE(slurp("args").find("\n--fit\n"), std::string::npos) << slurp("args");
    xprint("exit 3");
    send("%PDF-1.5");
    EXPECT_TRUE(noted("The desk one can't print without a driver"));
    xprint("exit 2");
    send("%PDF-1.5");
    EXPECT_TRUE(noted("The desk one can't be reached"));
    // A printer that's no longer in the file.
    std::ofstream(dir / "printers") << "Hall\tipp://192.168.0.10:631/hall\tHall\t\n";
    send("%PDF-1.5");
    EXPECT_TRUE(noted("Desk isn't one of this computer's printers any more"));
}

TEST_F(PrintServiceTest, Printers) {
    Client app;
    PrinterListPage pl{};
    app.send(Op::ListPrinters, uint32_t{0});
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(pl.running_, 1u); EXPECT_EQ(pl.total_, 2u); EXPECT_EQ(pl.count_, 1u);
    EXPECT_STREQ(pl.printer_.name_, "Desk"); EXPECT_STREQ(pl.printer_.description_, "The desk one"); EXPECT_STREQ(pl.printer_.location_, "Room 1");
    EXPECT_EQ(pl.printer_.is_default_, 1u);
    app.send(Op::ListPrinters, uint32_t{1});
    ASSERT_TRUE(app.read(pl));
    EXPECT_STREQ(pl.printer_.name_, "Hall"); EXPECT_EQ(pl.printer_.state_, 2u); EXPECT_EQ(pl.printer_.is_default_, 0u);
    app.send(Op::ListPrinters, uint32_t{2});
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(pl.count_, 0u); EXPECT_EQ(pl.total_, 2u);           // ("bad name" isn't one)
    xprint("true", "echo 'state 4'");
    app.send(Op::ListPrinters, uint32_t{0});
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(pl.printer_.state_, 1u);                             // printing
    fs::remove(dir / "printers");
    app.send(Op::ListPrinters, uint32_t{0});
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(pl.running_, 1u); EXPECT_EQ(pl.total_, 0u);
}

// Only one that was found can be added, by its number; its queue gets a name that's free.
TEST_F(PrintServiceTest, AddsOnlyWhatWasFound) {
    g_root.clear();
    Client c;
    AddedPrinter r{};
    c.send(Op::Add, uint32_t{12345});
    ASSERT_TRUE(c.read(r));
    EXPECT_EQ(-ESTALE, r.result_);
    EXPECT_TRUE(g_root.empty()) << "the root service isn't asked";

    ::setenv("FBX_NEARBY", "none", 1);
    FoundPrinterPage none{};
    c.send(Op::Find, uint32_t{0});
    ASSERT_TRUE(c.read(none));
    EXPECT_EQ(0u, none.valid_);

    // A printer called "Desk", as one that's there already.
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof(a);
    ASSERT_EQ(0, ::bind(fd, reinterpret_cast<sockaddr*>(&a), n));
    ASSERT_EQ(0, ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n));
    ::setenv("FBX_NEARBY", (std::to_string(ntohs(a.sin_port)) + ",1").c_str(), 1);
    std::thread t([fd] {
        char b[2048];
        sockaddr_in from{};
        socklen_t size = sizeof(from);
        const ssize_t got = ::recvfrom(fd, b, sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &size);
        if (got < 12) return;
        const auto u16 = [](std::string& s, unsigned v) { s += static_cast<char>(v >> 8); s += static_cast<char>(v & 255); };
        const auto named = [](std::initializer_list<std::string> parts) { std::string s; for (const auto& p : parts) { s += static_cast<char>(p.size()); s += p; } return s + std::string(1, 0); };
        std::string s(b, 2), srv, txt;
        for (const unsigned v : {0x8400u, 0u, 3u, 0u, 0u}) u16(s, v);
        const std::string full = named({"Desk", "_ipp", "_tcp", "local"});
        for (const unsigned v : {0u, 0u, 631u}) u16(srv, v);
        srv += named({"desk", "local"});
        for (const std::string one : {"rp=ipp/print", "pdl=image/urf", "note=Room 2"}) { txt += static_cast<char>(one.size()); txt += one; }
        for (const auto& [name, type, data] : {std::tuple{named({"_ipp", "_tcp", "local"}), 12u, full}, {full, 33u, srv}, {full, 16u, txt}}) {
            s += name;
            for (const unsigned v : {type, 1u, 0u, 10u, static_cast<unsigned>(data.size())}) u16(s, v);
            s += data;
        }
        (void)::sendto(fd, s.data(), s.size(), 0, reinterpret_cast<sockaddr*>(&from), size);
    });
    FoundPrinterPage found{};
    c.send(Op::Find, uint32_t{0});
    const bool answered = c.read(found);
    t.join();
    ::close(fd);
    ::setenv("FBX_NEARBY", "none", 1);
    ASSERT_TRUE(answered);
    ASSERT_EQ(1u, found.valid_);
    EXPECT_STREQ("Desk", found.name_);
    EXPECT_STREQ("Room 2", found.place_);

    // One that needs a driver (or doesn't answer) isn't added: the root service isn't asked.
    xprint("true", "echo 'takes nothing'; exit 3");
    c.send(Op::Add, found.id_);
    ASSERT_TRUE(c.read(r));
    EXPECT_EQ(-EHOSTUNREACH, r.result_);
    EXPECT_TRUE(g_root.empty());
    xprint("true");
    g_root_says = {-EEXIST, 0};                                // (as if another took the name meanwhile)
    c.send(Op::Add, found.id_);
    ASSERT_TRUE(c.read(r));
    EXPECT_EQ(0, r.result_);
    EXPECT_STREQ("Desk_2", r.name_);
    ASSERT_EQ(2u, g_root.size());
    EXPECT_EQ("printer.add", g_root[1].first);
    EXPECT_EQ("Desk_2\nipp://127.0.0.1:631/ipp/print\nDesk\nRoom 2", g_root[1].second);
}

TEST(PrintServiceText, WhatXprintSaid) {
    EXPECT_EQ(PrintService::said("waiting busy\njob 42\n", "job"), "42");
    EXPECT_EQ(PrintService::said("failed the printer said no\n", "failed"), "the printer said no");
    for (const char* s : {"", "job", "jobs 4\n", "the job 4\n"}) EXPECT_EQ(PrintService::said(s, "job"), "") << s;
}

// The printers file: what's wrong in a line leaves that line out, not the others.
TEST(PrintServiceText, PrintersFile) {
    using printerops::readList;
    const auto list = readList("A\tipp://192.168.0.9:631/ipp/print\tOffice\t2nd floor\n"
                               "B\tipp://192.168.0.9:631/ipp/print\tno place\n"                 // three fields
                               "C\tfile:///etc/passwd\tx\t\n"
                               "D\tipp://127.0.0.1:631/ipp/print\tthis computer\t\n"
                               "A\tipp://192.168.0.7:631/ipp/print\ttwice\t\n"
                               "E\tipps://10.0.0.3:443/ipp/print\tE\t\n");
    ASSERT_EQ(list.size(), 2u);
    EXPECT_EQ(list[0].shown, "Office");
    EXPECT_EQ(list[0].place, "2nd floor");
    EXPECT_EQ(list[1].name, "E");
    EXPECT_EQ(readList("D\tipp://127.0.0.1:631/ipp/print\tthis computer\t\n", true).size(), 1u);   // (the tests')
    const printerops::Add a{"Q", "ipp://192.168.0.2:631/ipp/print", "Shown", "Place"};
    EXPECT_EQ(readList(printerops::listLine(a)).at(0).uri, a.uri);
}

}  // namespace

TEST(PrintServiceText, WhatsWrongAtAPrinter) {
    using printerops::problemOf;
    using P = PrinterProblem;
    const auto is = [](std::vector<std::string> r, P p) { EXPECT_EQ(problemOf(r), static_cast<uint32_t>(p)) << (r.empty() ? "" : r[0]); };
    is({}, P::None);
    is({"none"}, P::None);
    is({"media-empty-error"}, P::NoPaper);
    is({"media-empty-warning"}, P::None);                  // (one tray of several)
    is({"media-needed"}, P::NoPaper);
    is({"toner-low-warning"}, P::LowInk);
    is({"marker-supply-empty-error"}, P::NoInk);
    is({"cover-open-error", "media-empty-error"}, P::Open);
    is({"media-empty-error", "media-jam-error", "toner-low-report"}, P::Jam);
    is({"toner-low-report"}, P::None);
    is({"connecting-to-device"}, P::None);                 // (not said to be an error)
    is({"made-up-thing-error"}, P::Attention);
    is({"offline-report", "offline"}, P::Away);
    is({"toner-low-warning", "made-up-thing-error"}, P::Attention);
}

// Settings removes one that's there, by its name; one that isn't, the root service isn't asked about.
TEST_F(PrintServiceTest, RemovesOne) {
    g_root.clear();
    Client c;
    AddedPrinter r{};
    PrinterName n{};
    std::strncpy(n.name_, "Nowhere", sizeof(n.name_) - 1);
    c.send(Op::Remove, n);
    ASSERT_TRUE(c.read(r));
    EXPECT_EQ(-ENOENT, r.result_);
    EXPECT_TRUE(g_root.empty());
    std::strncpy(n.name_, "Hall", sizeof(n.name_) - 1);
    c.send(Op::Remove, n);
    ASSERT_TRUE(c.read(r));
    EXPECT_EQ(0, r.result_);
    ASSERT_EQ(1u, g_root.size());
    EXPECT_EQ("printer.remove", g_root[0].first);
    EXPECT_EQ("Hall", g_root[0].second);
}

// By its address: asked first, and added with what it says of itself.
TEST_F(PrintServiceTest, AddsByAddress) {
    g_root.clear();
    Client c;
    AddedPrinter r{};
    const auto add = [&](const char* address) {
        PrinterAddress a{};
        std::strncpy(a.address_, address, sizeof(a.address_) - 1);
        c.send(Op::AddAddress, a);
        EXPECT_TRUE(c.read(r));
    };
    add("not an address");
    EXPECT_EQ(-EINVAL, r.result_);
    add("192.168.0.9; rm -rf /");
    EXPECT_EQ(-EINVAL, r.result_);
    add("192.168.0.9");                                     // Desk's: there already
    EXPECT_EQ(-EEXIST, r.result_);
    EXPECT_STREQ("The desk one", r.name_);
    xprint("true", "echo 'takes nothing'; exit 3");
    add("192.168.0.20");
    EXPECT_EQ(-EHOSTUNREACH, r.result_);
    EXPECT_TRUE(g_root.empty());
    xprint("true", "printf 'state 3\\nname Big Laser\\nplace Hall 2\\n'");
    add(" 192.168.0.20:8631 ");
    EXPECT_EQ(0, r.result_);
    EXPECT_STREQ("Big Laser", r.name_);
    ASSERT_EQ(1u, g_root.size());
    EXPECT_EQ("printer.add", g_root[0].first);
    EXPECT_EQ("Big_Laser\nipp://192.168.0.20:8631/ipp/print\nBig Laser\nHall 2", g_root[0].second);
}

// The list says what's wrong; a job held up by it is said once, in a notification.
TEST_F(PrintServiceTest, SaysWhatsWrongAtThePrinter) {
    xprint("echo 'job 42'", "printf 'state 5\\nreasons media-empty-error,toner-low-warning\\n'");
    Client app;
    PrinterListPage pl{};
    app.send(Op::ListPrinters, uint32_t{0});
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(static_cast<uint32_t>(PrinterProblem::NoPaper), pl.problem_);
    app.send(Op::ListPrinters, uint32_t{1});                 // Hall: not there
    ASSERT_TRUE(app.read(pl));
    EXPECT_EQ(static_cast<uint32_t>(PrinterProblem::Away), pl.problem_);
    // The job: held by a jam the first time it's asked about, done the next.
    const std::string d = dir.string();
    tool("xprint", "case \"$1\" in\nstate) echo 'state 3';;\nprint) echo 'job 42';;\n"
                   "job) if [ -f " + d + "/cleared ]; then echo 'state 9'; else touch " + d + "/cleared; printf 'state 5\\nprinter-reasons media-jam-error\\n'; fi;;\nesac");
    app.ask("report.pdf", true);
    shell.send(Op::Answer, yes("Desk"));
    PrintChoice c{};
    ASSERT_TRUE(app.read(c));
    app.send(Op::Submit, PrintSubmit{c.ticket_}, memory("%PDF-1.5"));
    PrintResponse r{};
    ASSERT_TRUE(app.read(r));
    EXPECT_TRUE(noted("Paper is stuck in The desk one | “report.pdf” prints once it's cleared", 200));
}
