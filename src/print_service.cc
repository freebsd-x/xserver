#include "xserver/aside.h"
#include "xserver/print_service.h"
#include "shared/logger.h"
#include "xserver/async_shell.h"
#include "xserver/config_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/notification_service.h"
#include "xserver/printers_nearby.h"
#include "xserver/priv_broker.h"
#include "xserver/priv_ops.h"
#include "xserver/shell_util.h"
#include "xserver/wire_string.h"
#include "xserver/words.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cups/cups.h>
#include <deque>
#include <mutex>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage&);   // xbus_dispatcher.cc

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
    (void)to.sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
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

// A printer can fail long after it took the job: look for ten minutes, and say so.
void follow(const std::string& printer, uint32_t id, const std::string& title) {
    for (int i = 0; i < 120; ++i) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        cups_job_t* jobs = nullptr;
        const int n = cupsGetJobs2(CUPS_HTTP_DEFAULT, &jobs, printer.c_str(), 0, CUPS_WHICHJOBS_ALL);
        int state = -1;
        for (int k = 0; k < n; ++k)
            if (jobs[k].id == static_cast<int>(id)) state = jobs[k].state;
        if (jobs) cupsFreeJobs(n, jobs);
        if (state == IPP_JSTATE_ABORTED) return notice({"Printing failed"}, {"{0} gave up on “{1}”", printer, cut(title, 60)});
        if (state != IPP_JSTATE_PENDING && state != IPP_JSTATE_PROCESSING && state != IPP_JSTATE_STOPPED) return;
        if (cups_dest_t* dest = cupsGetNamedDest(CUPS_HTTP_DEFAULT, printer.c_str(), nullptr)) {
            const char* s = cupsGetOption("printer-state", dest->num_options, dest->options);
            const bool stopped = s && std::string_view(s) == "5";
            cupsFreeDests(1, dest);
            if (stopped) return notice({"The printer has stopped"}, {"“{1}” waits in the queue of {0}", printer, cut(title, 60)});
        }
    }
}

void print(const std::string& path, Granted job) {
    auto args = PrintService::lpArguments(job.answer, job.title, job.own_pages);
    args.push_back(path);
    const std::string printer = wireString(job.answer.printer_);
    int rc = -1;
    std::string said = spawnArgvCapture(std::move(args), {.timeout_sec = 60, .exit_code = &rc, .merge_stderr = true});
    ::unlink(path.c_str());                      // (lp has sent it to cupsd)
    const uint32_t id = rc == 0 ? PrintService::jobId(said) : 0;
    shared::PrintResponse r{};
    r.success_ = id != 0;
    r.job_id_ = id;
    if (id != 0) {
        LOG_INFO("PrintService: job {} sent to {}", id, printer);
        notice({"Printing"}, {"“{1}” on {0}", printer, cut(job.title, 60)});
        follow(printer, id, job.title);
        return;
    }
    while (!said.empty() && std::isspace(static_cast<unsigned char>(said.back()))) said.pop_back();
    if (said.starts_with("lp: ")) said.erase(0, 4);
    LOG_WARN("PrintService: lp failed ({}): {}", rc, said);
    notice({"Couldn't print “{0}”", cut(job.title, 24)}, said.empty() ? Words{"The print system didn't answer"} : Words{"{0}", cut(oneLine(said), 140)});
}

}  // namespace

std::vector<PrintService::Printer> PrintService::parsePrinters(const std::string& lpstat, const std::string& standard) {
    std::string def;
    if (const size_t at = standard.find(": "); at != std::string::npos) {
        def = standard.substr(at + 2);
        def.resize(std::min(def.size(), def.find_first_of(" \r\n")));
    }
    std::vector<Printer> out;
    std::istringstream in(lpstat);
    for (std::string line; std::getline(in, line);) {
        if (line.ends_with('\r')) line.pop_back();
        // "printer NAME is idle.  enabled since …", "printer NAME now printing NAME-3.  …",
        // "printer NAME disabled since … -"
        if (line.starts_with("printer ")) {
            const size_t sp = line.find(' ', 8);
            Printer p;
            p.name = line.substr(8, sp == std::string::npos ? sp : sp - 8);
            const std::string rest = sp == std::string::npos ? "" : line.substr(sp);
            p.state = rest.starts_with(" disabled") ? 2 : rest.find(" now printing ") != std::string::npos ? 1 : 0;
            p.is_default = p.name == def;
            if (isValidPrinterName(p.name)) out.push_back(std::move(p));
        } else if (!out.empty()) {
            for (auto [key, field] : {std::pair{"\tDescription: ", &out.back().description}, {"\tLocation: ", &out.back().location}})
                if (line.starts_with(key)) *field = line.substr(std::strlen(key));
        }
    }
    return out;
}

std::vector<std::string> PrintService::lpArguments(const shared::PrintAnswer& a, const std::string& title, bool own_pages) {
    static constexpr const char* kPaper[] = {"Letter", "A4", "Legal", "A3"};
    std::vector<std::string> args{"lp", "-d", wireString(a.printer_), "-n", std::to_string(std::clamp(a.copies_, 1u, 99u)),
                                  "-t", title.empty() ? "Document" : title,
                                  "-o", std::string("media=") + kPaper[a.paper_ <= 3 ? a.paper_ : 1],
                                  "-o", a.duplex_ == 1 ? "sides=two-sided-long-edge" : a.duplex_ == 2 ? "sides=two-sided-short-edge" : "sides=one-sided",
                                  "-o", a.color_ == 1 ? "print-color-mode=monochrome" : "print-color-mode=color"};
    if (own_pages) {     // (an app's own pages were made for the paper, and only those chosen)
        args.insert(args.end(), {"-o", "print-scaling=fit"});
        if (a.from_ > 0) args.insert(args.end(), {"-P", std::to_string(a.from_) + "-" + std::to_string(std::max(a.from_, a.to_))});
    }
    args.push_back("--");
    return args;
}

uint32_t PrintService::jobId(const std::string& lp) noexcept {
    const size_t at = lp.find("request id is ");
    if (at == std::string::npos) return 0;
    const size_t end = std::min(lp.size(), lp.find_first_of(" \r\n", at + 14));
    const size_t dash = lp.rfind('-', end);
    if (dash == std::string::npos || dash < at) return 0;
    uint64_t id = 0;
    for (size_t i = dash + 1; i < end; ++i) {
        if (lp[i] < '0' || lp[i] > '9') return 0;
        if ((id = id * 10 + static_cast<uint64_t>(lp[i] - '0')) > 0x7fffffff) return 0;
    }
    return static_cast<uint32_t>(id);
}

// Asked of CUPS each time, on a thread of its own: it can take seconds to say no.
void PrintService::listPrinters(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept {
    uint32_t page = 0;
    std::memcpy(&page, msg.payload_, sizeof(page));
    shared::PrinterListPage pl{};
    pl.page_ = page;
    pl.running_ = spawnArgvCapture({"lpstat", "-r"}, {.timeout_sec = 5}).find("is running") != std::string::npos;
    if (pl.running_) {
        const auto all = parsePrinters(spawnArgvCapture({"lpstat", "-p", "-l"}, {.timeout_sec = 5}),
                                       spawnArgvCapture({"lpstat", "-d"}, {.timeout_sec = 5}));
        pl.total_ = static_cast<uint32_t>(all.size());
        if (page < all.size()) {
            const auto& p = all[page];
            pl.count_ = 1;
            put(pl.printer_.name_, p.name);
            put(pl.printer_.description_, p.description);
            put(pl.printer_.location_, p.location);
            pl.printer_.is_default_ = p.is_default;
            pl.printer_.state_ = p.state;
        }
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
        // (Twice: the print system may have been off, and the names it has not known.)
        for (int i = 0; i < 2; ++i) {
            std::vector<std::string> taken;
            for (const auto& q : parsePrinters(spawnArgvCapture({"lpstat", "-p", "-l"}, {.timeout_sec = 5}), "")) taken.push_back(q.name);
            const std::string name = printers::queueName(*p, taken);
            r.result_ = runPrivilegedOp(privops::kPrinterAdd, printerops::write({name, p->uri, p->name, p->place}));
            put(r.name_, name);
            if (r.result_ != -EEXIST) break;
        }
        LOG_INFO("PrintService: adding a printer: {}", r.result_);
    }
    reply(*client, msg.transaction_id_, Op::Add, r);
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
