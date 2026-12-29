#include "xserver/aside.h"
#include "xserver/print_service.h"
#include "shared/logger.h"
#include "xserver/async_shell.h"
#include "xserver/config_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/notification_service.h"
#include "xserver/peer_identity.h"
#include "xserver/printer_ops.h"
#include "xserver/printers_nearby.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/shell_util.h"
#include "xserver/spawn_util.h"
#include "xserver/wire_string.h"
#include "xserver/words.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage&);   // xbus_dispatcher.cc
namespace compositor { extern bool g_headless; }   // compositor_state.cc

namespace {

constexpr const char* kName = "com.freebsdx.Print";
constexpr const char* kLastKey = "print.last";       // "paper colour sides printer"
constexpr off_t       kMaxDocument = off_t{256} << 20;
using Op = shared::PrintSpoolerOpcode;

// Who has asked, in the order they did; the first is the one on the screen. Event loop only.
struct Asked {
    uint32_t                 id = 0;
    std::weak_ptr<IpcSocket> client;
    uint32_t                 tid = 0;
    shared::PrintAsk         what{};
    std::string              app;
};
// Answered with Print: one document may come for it.
struct Granted {
    std::weak_ptr<IpcSocket> client;
    shared::PrintAnswer      answer{};
    std::string              title;
    bool                     own_pages = false;
};
std::deque<Asked>                               g_asked;
std::vector<std::pair<uint32_t, Granted>>       g_granted;
uint32_t                                        g_next = 1;

// What the last look for printers found, by the numbers they were told by.
std::mutex                                                g_found_mu;
std::vector<std::pair<uint32_t, printers::Printer>>       g_found;
uint32_t                                                  g_found_next = 1;
std::mutex                                                g_adding;    // one at a time

// One job at a time to each printer: the queue.
std::mutex                                                g_queues_mu;
std::map<std::string, std::shared_ptr<std::mutex>>        g_queues;

std::mutex                                                g_where_mu;
std::string                                               g_program, g_list;   // (the tests')

std::mutex                                                g_notices_mu;
std::vector<std::pair<Words, Words>>                      g_notices;   // title, message

void notice(Words title, Words message) {
    std::lock_guard lk(g_notices_mu);
    g_notices.emplace_back(std::move(title), std::move(message));
}

// `size` bytes at most, and whole characters.
std::string cut(std::string s, size_t size) {
    if (s.size() <= size) return s;
    while (size > 0 && (s[size] & 0xC0) == 0x80) --size;
    s.resize(size);
    return s;
}

template <size_t N>
void put(char (&field)[N], const std::string& s) {
    const std::string fits = cut(s, N - 1);
    std::memcpy(field, fits.data(), fits.size());
    field[fits.size()] = '\0';
}

// One line of plain text: titles come from apps.
std::string oneLine(std::string s) {
    std::erase_if(s, [](unsigned char c) { return c < 0x20 || c == 0x7F; });
    return s;
}

template <typename T>
void reply(IpcSocket& to, uint32_t tid, Op op, const T& payload) {
    shared::XBusMessage m{};
    m.transaction_id_ = tid;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, &payload, sizeof(payload));
    (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

void choice(const std::weak_ptr<IpcSocket>& to, uint32_t tid, const shared::PrintChoice& c) {
    if (auto client = to.lock()) reply(*client, tid, Op::Ask, c);
}

void refuse(const std::weak_ptr<IpcSocket>& to, uint32_t tid, const std::string& why) {
    shared::PrintChoice c{};
    put(c.error_, why);
    choice(to, tid, c);
}

// The document, copied to a file only we can name or write: what's checked is what's
// printed, whatever the app does to its memory meanwhile. Returns the path.
std::string copyOf(int fd, std::string& error) {
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) { error = "the document didn't arrive"; return {}; }
    if (st.st_size > kMaxDocument) { error = "the document is too large"; return {}; }
    // In $TMPDIR if it's set (an absolute path), else /tmp.
    const char* tmp = std::getenv("TMPDIR");
    std::string where = tmp && tmp[0] == '/' ? std::string(tmp) : std::string("/tmp");
    while (where.size() > 1 && where.back() == '/') where.pop_back();
    std::string name = where + "/fbx-print-XXXXXX";
    char* path = name.data();
    UniqueFd to(::mkostemp(path, O_CLOEXEC));
    if (!to) { error = std::strerror(errno); return {}; }
    std::vector<char> block(1 << 20);
    bool good = true;
    for (off_t at = 0; good && at < st.st_size;) {
        const ssize_t n = ::pread(fd, block.data(), std::min<size_t>(block.size(), static_cast<size_t>(st.st_size - at)), at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = "the document couldn't be read"; good = false; break; }
        if (at == 0 && (n < 5 || std::memcmp(block.data(), "%PDF-", 5) != 0)) { error = "the document isn't a PDF"; good = false; break; }
        for (ssize_t done = 0; done < n;) {
            const ssize_t w = ::write(to.get(), block.data() + done, static_cast<size_t>(n - done));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { error = std::strerror(errno); good = false; break; }
            done += w;
        }
        at += n;
    }
    if (good) return path;
    ::unlink(path);
    return {};
}

std::string program() {
    {
        std::lock_guard lk(g_where_mu);
        if (!g_program.empty()) return g_program;
    }
    return spawn::firstExecutable({peer::ownDirectory() + "xprint", "/usr/local/bin/xprint"});
}

// The printers that were added. In a test desktop, the file it was given, and printers on
// this computer may be in it.
std::vector<printerops::Add> printersAdded() {
    std::string path;
    {
        std::lock_guard lk(g_where_mu);
        path = g_list;
    }
    const char* test = path.empty() && compositor::g_headless ? std::getenv("FBX_TEST_PRINTERS") : nullptr;
    const bool here = !path.empty() || test;
    if (path.empty()) path = test ? test : printerops::kPrintersFile;
    std::ifstream in(path);
    std::string text((std::istreambuf_iterator<char>(in)), {});
    if (text.size() > (1u << 20)) return {};
    return printerops::readList(text, here);
}

std::optional<printerops::Add> printerNamed(const std::string& name) {
    for (auto& p : printersAdded()) if (p.name == name) return p;
    return std::nullopt;
}

std::vector<std::string> reasonsOf(const std::string& said) {
    std::vector<std::string> out;
    std::istringstream in(said);
    for (std::string r; std::getline(in, r, ',');) if (!r.empty()) out.push_back(r);
    return out;
}

// What's said once when a job waits for it to be put right.
void tellProblem(uint32_t problem, const std::string& shown, const std::string& title) {
    using P = shared::PrinterProblem;
    const std::string t = cut(title, 60);
    switch (static_cast<P>(problem)) {
        case P::NoPaper:   return notice({"{0} is out of paper", shown}, {"“{0}” prints once paper is put in", t});
        case P::Jam:       return notice({"Paper is stuck in {0}", shown}, {"“{0}” prints once it's cleared", t});
        case P::Open:      return notice({"A cover of {0} is open", shown}, {"“{0}” prints once it's closed", t});
        case P::NoInk:     return notice({"{0} is out of ink or toner", shown}, {"“{0}” prints once it's replaced", t});
        case P::Attention: return notice({"{0} needs attention", shown}, {"“{0}” waits at the printer", t});
        default:           return;
    }
}

std::shared_ptr<std::mutex> queueOf(const std::string& printer) {
    std::lock_guard lk(g_queues_mu);
    auto& q = g_queues[printer];
    if (!q) q = std::make_shared<std::mutex>();
    return q;
}

// A printer can fail long after it took the job: look for ten minutes, and say so.
void follow(const printerops::Add& printer, uint32_t id, const std::string& title) {
    const std::string shown = printer.shown.empty() ? printer.name : printer.shown;
    std::vector<uint32_t> told;
    for (int i = 0; i < 120; ++i) {
        std::this_thread::sleep_for(std::chrono::seconds(i == 0 ? 2 : 5));
        int rc = -1;
        const std::string out = spawnArgvCapture({program(), "job", printer.uri, std::to_string(id)}, {.timeout_sec = 30, .exit_code = &rc});
        if (rc != 0) continue;                          // (asked again: it may be asleep)
        const int state = std::atoi(PrintService::said(out, "state").c_str());
        if (state == 8) return notice({"Printing failed"}, {"{0} gave up on “{1}”", shown, cut(title, 60)});
        if (state == 6) return notice({"The printer has stopped"}, {"“{1}” waits at {0}", shown, cut(title, 60)});
        if (state != 3 && state != 4 && state != 5) return;     // completed, or cancelled at the printer
        const uint32_t problem = printerops::problemOf(reasonsOf(PrintService::said(out, "printer-reasons")));
        if (problem != 0 && std::ranges::find(told, problem) == told.end()) {
            told.push_back(problem);
            tellProblem(problem, shown, title);
        }
    }
}

void print(const std::string& path, Granted job) {
    const std::string name = wireString(job.answer.printer_);
    const auto printer = printerNamed(name);
    if (!printer) {
        ::unlink(path.c_str());
        return notice({"Couldn't print “{0}”", cut(job.title, 24)}, {"{0} isn't one of this computer's printers any more", name});
    }
    const std::string shown = printer->shown.empty() ? printer->name : printer->shown;
    std::vector<std::string> args{program(), "print", printer->uri, path};
    for (auto& a : PrintService::xprintArguments(job.answer, job.title, job.own_pages)) args.push_back(std::move(a));
    int rc = -1;
    std::string out;
    {
        const auto queue = queueOf(printer->name);
        std::lock_guard one(*queue);                    // (the job before goes first)
        out = spawnArgvCapture(std::move(args), {.timeout_sec = 900, .exit_code = &rc});
    }
    ::unlink(path.c_str());
    const uint32_t id = rc == 0 ? static_cast<uint32_t>(std::strtoul(PrintService::said(out, "job").c_str(), nullptr, 10)) : 0;
    if (rc == 0) {
        LOG_INFO("PrintService: job {} taken by {}", id, printer->name);
        notice({"Printing"}, {"“{1}” on {0}", shown, cut(job.title, 60)});
        if (id != 0) follow(*printer, id, job.title);
        return;
    }
    std::string why = PrintService::said(out, "failed");
    LOG_WARN("PrintService: xprint ended {}: {}", rc, why);
    notice({"Couldn't print “{0}”", cut(job.title, 24)},
           rc == 3      ? Words{"{0} can't print without a driver", shown}
           : rc == 2    ? Words{"{0} can't be reached", shown}
           : why.empty() ? Words{"The printer didn't answer"} : Words{"{0}", cut(oneLine(why), 140)});
}

}  // namespace

std::vector<std::string> PrintService::xprintArguments(const shared::PrintAnswer& a, const std::string& title, bool own_pages) {
    std::vector<std::string> args{"--copies", std::to_string(std::clamp(a.copies_, 1u, 99u)),
                                  "--paper", std::to_string(a.paper_ <= 3 ? a.paper_ : 1),
                                  "--sides", a.duplex_ == 1 ? "two-sided-long-edge" : a.duplex_ == 2 ? "two-sided-short-edge" : "one-sided",
                                  "--title", title.empty() ? "Document" : title};
    if (a.color_ == 1) args.push_back("--mono");
    if (own_pages) {     // (an app's own pages were made for the paper, and only those chosen)
        args.push_back("--fit");
        if (a.from_ > 0) args.insert(args.end(), {"--pages", std::to_string(a.from_) + "-" + std::to_string(std::max(a.from_, a.to_))});
    }
    return args;
}

std::string PrintService::said(const std::string& out, std::string_view key) {
    std::istringstream in(out);
    for (std::string line; std::getline(in, line);)
        if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == ' ') return line.substr(key.size() + 1);
    return {};
}

void PrintService::useProgram(std::string path) { std::lock_guard lk(g_where_mu); g_program = std::move(path); }
void PrintService::useList(std::string path) { std::lock_guard lk(g_where_mu); g_list = std::move(path); }

// The printers added, each asked how it is, on a thread of its own: it can take seconds to say
// nothing. The first is the one chosen when nothing else was.
void PrintService::listPrinters(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    uint32_t page = 0;
    std::memcpy(&page, msg.payload_, sizeof(page));
    shared::PrinterListPage pl{};
    pl.page_ = page;
    pl.running_ = 1;                                  // (printing is ours: always there)
    const auto all = printersAdded();
    pl.total_ = static_cast<uint32_t>(all.size());
    if (page < all.size()) {
        const auto& p = all[page];
        pl.count_ = 1;
        put(pl.printer_.name_, p.name);
        put(pl.printer_.description_, p.shown);
        put(pl.printer_.location_, p.place);
        pl.printer_.is_default_ = page == 0;
        int rc = -1;
        const std::string out = spawnArgvCapture({program(), "state", p.uri}, {.timeout_sec = 4, .exit_code = &rc});
        const int state = std::atoi(said(out, "state").c_str());
        pl.printer_.state_ = rc != 0 ? 2 : state == 5 ? 2 : state == 4 ? 1 : 0;   // (not there: stopped)
        pl.problem_ = rc != 0 ? static_cast<uint32_t>(shared::PrinterProblem::Away) : printerops::problemOf(reasonsOf(said(out, "reasons")));
    }
    reply(*client, msg.transaction_id_, Op::ListPrinters, pl);
}

void PrintService::find(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) {
    uint32_t page = 0;
    std::memcpy(&page, msg.payload_, sizeof(page));
    if (page == 0) {
        auto now = printers::look();
        std::ranges::sort(now, {}, &printers::Printer::name);
        std::lock_guard lk(g_found_mu);
        g_found.clear();
        for (auto& p : now) g_found.emplace_back(g_found_next++, std::move(p));
        LOG_INFO("PrintService: {} printers nearby", g_found.size());
    }
    shared::FoundPrinterPage r{};
    {
        std::lock_guard lk(g_found_mu);
        if (page < g_found.size()) {
            const auto& [id, p] = g_found[page];
            r.valid_ = 1;
            r.has_more_ = page + 1 < g_found.size();
            r.id_ = id;
            r.color_ = p.color;
            r.two_sided_ = p.two_sided;
            put(r.name_, p.name);
            put(r.model_, p.model);
            put(r.place_, p.place);
            put(r.address_, p.address);
        }
    }
    reply(*client, msg.transaction_id_, Op::Find, r);
}

void PrintService::add(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) {
    uint32_t id = 0;
    std::memcpy(&id, msg.payload_, sizeof(id));
    shared::AddedPrinter r{};
    r.result_ = -ESTALE;
    std::optional<printers::Printer> p;
    {
        std::lock_guard lk(g_found_mu);
        for (const auto& [n, one] : g_found) if (n == id) p = one;
    }
    if (p) {
        std::lock_guard one(g_adding);
        // Asked first whether it prints without a driver: nothing is added that can't.
        int rc = -1;
        (void)spawnArgvCapture({program(), "state", p->uri}, {.timeout_sec = 20, .exit_code = &rc});
        if (rc != 0) r.result_ = -EHOSTUNREACH;
        // (Twice: another may have taken the name meanwhile.)
        for (int i = 0; rc == 0 && i < 2; ++i) {
            std::vector<std::string> taken;
            for (const auto& q : printersAdded()) taken.push_back(q.name);
            const std::string name = printers::queueName(*p, taken);
            r.result_ = runPrivilegedOp(privops::kPrinterAdd, printerops::write({name, p->uri, p->name, p->place}));
            put(r.name_, name);
            if (r.result_ != -EEXIST) break;
        }
        LOG_INFO("PrintService: adding a printer: {}", r.result_);
    }
    reply(*client, msg.transaction_id_, Op::Add, r);
}

// One of this computer's printers taken away; for administrators.
void PrintService::remove(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) {
    shared::PrinterName n{};
    std::memcpy(&n, msg.payload_, sizeof(n));
    const std::string name = wireString(n.name_);
    shared::AddedPrinter r{};
    put(r.name_, name);
    std::lock_guard one(g_adding);
    r.result_ = !printerNamed(name) ? -ENOENT : runPrivilegedOp(privops::kPrinterRemove, name);
    LOG_INFO("PrintService: removing a printer: {}", r.result_);
    reply(*client, msg.transaction_id_, Op::Remove, r);
}

// A printer by its address, for one the look on the network doesn't find: "192.168.0.9", or
// with ":port". It's asked what it is, at IPP Everywhere's and AirPrint's own place for it
// (ipp/print), before anything is added.
void PrintService::addAddress(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) {
    shared::PrinterAddress pa{};
    std::memcpy(&pa, msg.payload_, sizeof(pa));
    std::string address = wireString(pa.address_);
    std::erase_if(address, [](unsigned char c) { return std::isspace(c); });
    if (address.find(':') == std::string::npos) address += ":631";
    const std::string uri = "ipp://" + address + "/ipp/print";
    shared::AddedPrinter r{};
    if (!printerops::printerUri(uri, compositor::g_headless)) {
        r.result_ = -EINVAL;
        return reply(*client, msg.transaction_id_, Op::AddAddress, r);
    }
    std::lock_guard one(g_adding);
    int rc = -1;
    const std::string out = spawnArgvCapture({program(), "state", uri}, {.timeout_sec = 20, .exit_code = &rc});
    if (rc != 0) {
        r.result_ = -EHOSTUNREACH;
        return reply(*client, msg.transaction_id_, Op::AddAddress, r);
    }
    printers::Printer p;
    p.name = said(out, "name");
    if (p.name.empty()) p.name = said(out, "model");
    if (p.name.empty()) p.name = address.substr(0, address.find(':'));
    p.place = said(out, "place");
    p.uri = uri;
    p.name = cut(oneLine(p.name), 120);
    p.place = cut(oneLine(p.place), 120);
    for (int i = 0; i < 2; ++i) {
        std::vector<std::string> taken;
        for (const auto& q : printersAdded()) {
            if (q.uri == uri) { r.result_ = -EEXIST; put(r.name_, q.shown.empty() ? q.name : q.shown); return reply(*client, msg.transaction_id_, Op::AddAddress, r); }
            taken.push_back(q.name);
        }
        const std::string name = printers::queueName(p, taken);
        r.result_ = runPrivilegedOp(privops::kPrinterAdd, printerops::write({name, p.uri, p.name, p.place}));
        put(r.name_, p.name);
        if (r.result_ != -EEXIST) break;
    }
    LOG_INFO("PrintService: adding a printer by its address: {}", r.result_);
    reply(*client, msg.transaction_id_, Op::AddAddress, r);
}

void PrintService::ask(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, bool has_focus, const std::string& app) {
    if (!has_focus) return refuse(client, msg.transaction_id_, "its window isn't in front");
    for (const auto& a : g_asked)
        if (a.client.lock() == client) return refuse(client, msg.transaction_id_, "another document is waiting");
    Asked a{g_next++, client, msg.transaction_id_, {}, app};
    std::memcpy(&a.what, msg.payload_, sizeof(a.what));
    g_asked.push_back(std::move(a));
    if (g_asked.size() == 1) showNext();
}

// The first in the queue whose app is still there goes on the screen.
void PrintService::showNext() {
    while (!g_asked.empty()) {
        const Asked& a = g_asked.front();
        if (!a.client.expired()) {
            shared::PrintShow show{};
            show.id_ = a.id;
            show.pages_ = a.what.pages_;
            show.own_pages_ = a.what.own_pages_;
            put(show.title_, oneLine(wireString(a.what.title_)));
            put(show.app_, a.app);
            std::istringstream last(ConfigService::get(kLastKey, "1 0 0 ?"));
            std::string printer;
            if (!(last >> show.paper_ >> show.color_ >> show.duplex_) || show.paper_ > 3 || show.color_ > 1 || show.duplex_ > 2)
                show.paper_ = 1, show.color_ = show.duplex_ = 0;
            if (last >> printer && (printer == "?" || isValidPrinterName(printer))) put(show.printer_, printer);
            shared::XBusMessage m{};
            std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
            m.opcode_ = static_cast<uint32_t>(Op::Show);
            std::memcpy(m.payload_, &show, sizeof(show));
            if (SendToShell(m)) return;
            refuse(a.client, a.tid, "the desktop can't show its print window");
        }
        g_asked.pop_front();
    }
}

void PrintService::answer(const std::shared_ptr<IpcSocket>& shell, const shared::XBusMessage& msg) {
    shared::PrintAnswer ans{};
    std::memcpy(&ans, msg.payload_, sizeof(ans));
    shared::PrintResponse ok{};
    if (!g_asked.empty() && g_asked.front().id == ans.id_) {
        const Asked a = std::move(g_asked.front());
        g_asked.pop_front();
        const std::string printer = wireString(ans.printer_), title = oneLine(wireString(a.what.title_));
        shared::PrintChoice c{};
        if (a.client.expired()) {
            if (ans.print_) notice({"Couldn't print “{0}”", cut(title, 24)}, a.app.empty() ? Words{"The app has been closed"} : Words{"{0} has been closed", a.app});
        } else if (!printer.empty() && !isValidPrinterName(printer)) {
            refuse(a.client, a.tid, "that printer can't be used");
        } else {
            if (ans.print_) {
                c.print_ = 1;
                c.save_ = printer.empty();
                c.paper_ = ans.paper_ <= 3 ? ans.paper_ : 1;
                c.from_ = ans.from_;
                c.to_ = ans.to_;
                if (!c.save_) {
                    std::erase_if(g_granted, [&](const auto& g) { return g.second.client.expired(); });
                    g_granted.push_back({a.id, {a.client, ans, title, a.what.own_pages_ != 0}});
                    c.ticket_ = a.id;
                }
                ConfigService::set(kLastKey, std::to_string(c.paper_) + " " + std::to_string(std::min(ans.color_, 1u)) + " " +
                                             std::to_string(ans.duplex_ <= 2 ? ans.duplex_ : 0) + (printer.empty() ? "" : " " + printer));
            }
            choice(a.client, a.tid, c);
        }
        ok.success_ = 1;
        showNext();
    }
    reply(*shell, msg.transaction_id_, Op::Answer, ok);
}

void PrintService::submit(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, UniqueFd fd) {
    shared::PrintSubmit s{};
    std::memcpy(&s, msg.payload_, sizeof(s));
    shared::PrintResponse r{};
    const auto it = std::find_if(g_granted.begin(), g_granted.end(),
                                 [&](const auto& g) { return g.first == s.ticket_ && g.second.client.lock() == client; });
    if (it == g_granted.end()) {
        LOG_WARN("PrintService: a document nobody asked for, refused");
        put(r.message_, "Nobody asked for this to be printed");
        return reply(*client, msg.transaction_id_, Op::Submit, r);
    }
    Granted job = std::move(it->second);
    g_granted.erase(it);
    r.success_ = 1;                               // (accepted; the rest a notification says)
    reply(*client, msg.transaction_id_, Op::Submit, r);
    auto document = std::make_shared<UniqueFd>(std::move(fd));
    aside([document, job = std::move(job)] {
        std::string error;
        const std::string path = copyOf(document->get(), error);
        *document = UniqueFd{};
        if (path.empty()) notice({"Couldn't print “{0}”", cut(job.title, 24)}, {error});
        else print(path, job);
    });
}

void PrintService::poll() noexcept {
    std::vector<std::pair<Words, Words>> now;
    {
        std::lock_guard lk(g_notices_mu);
        now.swap(g_notices);
    }
    for (const auto& [title, message] : now) {
        shared::NotificationPayload n{};
        n.timeout_ms_ = 6000;
        put(n.title_, title.said());
        put(n.message_, message.said());
        put(n.app_name_, "Printing");
        NotificationService::post(n);
    }
    // The app whose window is up may have gone, with others waiting behind it.
    if (g_asked.size() > 1 && g_asked.front().client.expired()) {
        g_asked.pop_front();
        showNext();
    }
}

void PrintService::ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg, UniqueFd* fd,
                                  bool has_focus, const std::string& app) noexcept {
    try {
        switch (static_cast<Op>(msg.opcode_)) {
            case Op::ListPrinters: aside([client, msg] { listPrinters(client, msg); }); break;
            case Op::Find:   aside([client, msg] { find(client, msg); }); break;
            case Op::Add:    aside([client, msg] { add(client, msg); }); break;
            case Op::Remove: aside([client, msg] { remove(client, msg); }); break;
            case Op::AddAddress: aside([client, msg] { addAddress(client, msg); }); break;
            case Op::Ask:    ask(client, msg, has_focus, app); break;
            case Op::Answer: if (client->isTrusted()) answer(client, msg); break;
            case Op::Submit: submit(client, msg, fd ? std::move(*fd) : UniqueFd{}); break;
            default: LOG_WARN("PrintService: unknown request {}", msg.opcode_); break;
        }
    } catch (const std::exception& e) {
        LOG_WARN("PrintService: {}", e.what());
    }
}

} // namespace fbx::xserver
