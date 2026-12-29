// xprint: printing without CUPS. Started by the desktop for one thing at a time, as the person
// who prints, and done when it's done: a fault in here takes one print job with it, never the
// desktop. It talks IPP to a printer that needs no driver (IPP Everywhere, AirPrint): the PDF
// as it is where the printer takes PDF, else its pages drawn by pdfium as PWG Raster or URF.
//
//   xprint state URI                 what the printer is and takes: "key value" lines; "reasons"
//                                    is what it says is wrong (printer-state-reasons), a comma apart
//   xprint print URI FILE [options]  sends FILE (a PDF); says "job N" once it's taken
//   xprint job URI N                 the job's state: "state N", "reasons ..." (the job's) and
//                                    "printer-reasons ..." (the printer's, now)
//
// Options: --copies N, --paper 0-3 (Letter, A4, Legal, A3), --sides KEYWORD, --mono,
// --pages FROM-TO, --fit, --title TEXT, --wait SECONDS (how long a busy or absent printer is
// waited for; 600).
//
// Exit: 0 done; 1 the printer said no ("failed ..." says why); 2 it can't be reached;
// 3 it needs a driver (takes neither PDF nor a raster we write).
//
// What a printer says is read by ipp.h, which checks every length. Our own (MIT).

#include "xserver/ipp.h"
#include "xserver/print_raster.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fcntl.h>
#include <fpdfview.h>
#include <functional>
#include <optional>
#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver;

namespace {

constexpr size_t kMostAnswer = 4u << 20;

void say(const std::string& line) {
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);
}

// One line of what a printer says: no line breaks or control bytes in it.
std::string plain(std::string s, size_t most = 200) {
    std::erase_if(s, [](unsigned char c) { return c < 0x20 || c == 0x7F; });
    if (s.size() > most) s.resize(most);
    return s;
}

std::string user() {
    if (const passwd* pw = ::getpwuid(::getuid())) return pw->pw_name;
    return "user";
}

// ipp://host:port/path → http://host:port/path (ipps → https).
std::string httpOf(const std::string& uri) {
    if (uri.starts_with("ipps://")) return "https://" + uri.substr(7);
    if (uri.starts_with("ipp://")) return "http://" + uri.substr(6);
    return {};
}

struct Answer {
    bool        reached = false;          // an HTTP answer came back at all
    long        http = 0;
    std::string body;
    std::string error;                    // curl's, if it didn't reach
};

// What's sent after the IPP message: nothing, a file, or what `more` makes, piece by piece
// (returns false once it has nothing more).
struct Body {
    std::string                         head;
    int                                 fd = -1;
    off_t                               fd_size = 0;
    std::function<bool(std::string&)>   more;
    // (being sent)
    std::string                         buffer;
    size_t                              at = 0;
    bool                                head_sent = false, done = false;
};

size_t readBody(char* to, size_t size, size_t n, void* p) {
    auto& b = *static_cast<Body*>(p);
    const size_t room = size * n;
    while (b.at >= b.buffer.size() && !b.done) {
        b.buffer.clear();
        b.at = 0;
        if (!b.head_sent) { b.buffer = std::move(b.head); b.head_sent = true; continue; }
        if (b.fd >= 0) {
            b.buffer.resize(1 << 16);
            const ssize_t got = ::read(b.fd, b.buffer.data(), b.buffer.size());
            if (got < 0) return CURL_READFUNC_ABORT;
            b.buffer.resize(static_cast<size_t>(got));
            if (got == 0) b.done = true;
            continue;
        }
        if (!b.more || !b.more(b.buffer)) b.done = true;
    }
    const size_t k = std::min(room, b.buffer.size() - b.at);
    std::memcpy(to, b.buffer.data() + b.at, k);
    b.at += k;
    return k;
}

size_t writeAnswer(char* from, size_t size, size_t n, void* p) {
    auto& s = *static_cast<std::string*>(p);
    if (s.size() + size * n > kMostAnswer) return 0;
    s.append(from, size * n);
    return size * n;
}

Answer post(const std::string& uri, Body body, long connect_s = 10) {
    Answer a;
    CURL* c = curl_easy_init();
    if (!c) { a.error = "no curl"; return a; }
    curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/ipp");
    headers = curl_slist_append(headers, "Expect:");
    const bool sized = !body.more;
    if (!sized) headers = curl_slist_append(headers, "Transfer-Encoding: chunked");
    const std::string url = httpOf(uri);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_READFUNCTION, readBody);
    curl_easy_setopt(c, CURLOPT_READDATA, &body);
    if (sized) curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.head.size()) + body.fd_size);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeAnswer);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &a.body);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, connect_s);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);          // (a printer that stops answering)
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 120L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    // A printer's certificate is its own, made by itself: there's no one to vouch for it. The
    // address was chosen by an administrator, on this network; the link is still encrypted.
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    const CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &a.http);
    a.reached = rc == CURLE_OK || a.http != 0;
    if (rc != CURLE_OK) a.error = curl_easy_strerror(rc);
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    return a;
}

uint32_t g_request = 1;

std::string joinedReasons(const ipp::Message& m, std::string_view name) {
    std::string out;
    for (const auto& s : m.texts(name)) out += (out.empty() ? "" : ",") + plain(s, 60);
    return out;
}

// An IPP request without a document; the answer, if one came that can be read.
std::optional<ipp::Message> ask(const std::string& uri, const ipp::Message& m, Answer* raw = nullptr) {
    Body b;
    b.head = ipp::encode(m);
    Answer a = post(uri, std::move(b));
    std::optional<ipp::Message> got;
    if (a.reached && a.http == 200) got = ipp::decode(a.body);
    if (raw) *raw = std::move(a);
    return got;
}

std::optional<ipp::Message> attributes(const std::string& uri, Answer* raw = nullptr) {
    auto m = ipp::request(ipp::GetPrinterAttributes, g_request++, uri, user());
    m.add(ipp::Group::Operation, ipp::Tag::Keyword, "requested-attributes",
          std::vector<std::string>{"printer-description", "media-supported", "document-format-supported"});
    return ask(uri, m, raw);
}

// What it takes, the way we'd send it.
struct Way {
    enum Kind { Pdf, Pwg, Urf, None } kind = None;
    std::vector<uint32_t> dpis;            // raster: what it takes
    bool gray = false, color = false;      // raster: sgray_8, srgb_8 (W8, SRGB24)
};

Way wayOf(const ipp::Message& p, bool want_pdf) {
    Way w;
    const bool pdf = p.has("document-format-supported", "application/pdf");
    if (pdf && want_pdf) { w.kind = Way::Pdf; return w; }
    if (p.has("document-format-supported", "image/pwg-raster")) {
        w.kind = Way::Pwg;
        if (const auto* r = p.find("pwg-raster-document-resolution-supported"))
            for (const auto& v : r->values) if (v.units == 3 && v.a == v.b && v.a >= 75 && v.a <= 1200) w.dpis.push_back(static_cast<uint32_t>(v.a));
        w.gray = p.has("pwg-raster-document-type-supported", "sgray_8");
        w.color = p.has("pwg-raster-document-type-supported", "srgb_8");
    } else if (p.has("document-format-supported", "image/urf")) {
        w.kind = Way::Urf;
        for (const auto& s : p.texts("urf-supported")) {
            if (s == "W8") w.gray = true;
            if (s == "SRGB24") w.color = true;
            if (s.starts_with("RS")) {          // "RS300" or "RS300-600"
                size_t at = 2;
                while (at < s.size()) {
                    const size_t end = s.find('-', at);
                    const auto n = std::strtoul(s.substr(at, end - at).c_str(), nullptr, 10);
                    if (n >= 75 && n <= 1200) w.dpis.push_back(static_cast<uint32_t>(n));
                    if (end == std::string::npos) break;
                    at = end + 1;
                }
            }
        }
    }
    if (w.kind != Way::None && w.dpis.empty()) w.kind = pdf ? Way::Pdf : Way::None;
    if (w.kind == Way::Pwg || w.kind == Way::Urf) {
        if (!w.gray && !w.color) w.kind = pdf ? Way::Pdf : Way::None;
    }
    if (w.kind == Way::None && pdf) w.kind = Way::Pdf;
    return w;
}

uint32_t dpiOf(const Way& w) {
    auto d = w.dpis;
    std::ranges::sort(d);
    for (const uint32_t x : d) if (x >= 300) return x;
    return d.empty() ? 300 : d.back();
}

int state(const std::string& uri) {
    Answer raw;
    const auto p = attributes(uri, &raw);
    if (!p) {
        say("failed " + plain(raw.reached ? "the printer's answer couldn't be read (HTTP " + std::to_string(raw.http) + ")" : raw.error));
        return 2;
    }
    if (!ipp::ok(p->code)) { say("failed " + plain(p->text("status-message"))); return 1; }
    say("state " + std::to_string(p->integer("printer-state").value_or(ipp::Idle)));
    say("name " + plain(p->text("printer-info").empty() ? p->text("printer-name") : p->text("printer-info")));
    say("model " + plain(p->text("printer-make-and-model")));
    say("place " + plain(p->text("printer-location")));
    say("color " + std::to_string(p->integer("color-supported").value_or(0)));
    say("two-sided " + std::to_string(p->has("sides-supported", "two-sided-long-edge")));
    say("accepting " + std::to_string(p->integer("printer-is-accepting-jobs").value_or(1)));
    say("reasons " + joinedReasons(*p, "printer-state-reasons"));
    const Way w = wayOf(*p, true);
    say(std::string("takes ") + (w.kind == Way::Pdf ? "pdf" : w.kind == Way::Pwg ? "pwg" : w.kind == Way::Urf ? "urf" : "nothing"));
    return w.kind == Way::None ? 3 : 0;
}

struct Options {
    uint32_t    copies = 1, paper = 1;
    std::string sides = "one-sided", title = "Document";
    bool        mono = false, fit = false;
    int32_t     from = 0, to = 0;
    int         wait_s = 600;
};

// Draws the chosen pages, one at a time, for a raster job.
class Pages {
public:
    Pages(FPDF_DOCUMENT doc, raster::Kind kind, const raster::Page& look, int32_t from, int32_t to)
        : doc_(doc), kind_(kind), look_(look) {
        const int n = FPDF_GetPageCount(doc);
        first_ = from > 0 ? std::min(from, n) - 1 : 0;
        last_ = to > 0 ? std::min(to, n) - 1 : n - 1;
        if (last_ < first_) last_ = first_;
        look_.pages = static_cast<uint32_t>(last_ - first_ + 1);
        next_ = first_;
    }
    bool operator()(std::string& out) {
        if (!begun_) { begun_ = true; out = raster::begin(kind_, look_.pages); return true; }
        if (next_ > last_) return false;
        FPDF_PAGE page = FPDF_LoadPage(doc_, next_++);
        std::vector<uint8_t> px(static_cast<size_t>(look_.width) * look_.height * look_.channels, 0xFF);
        if (page) {
            FPDF_BITMAP bmp = FPDFBitmap_Create(static_cast<int>(look_.width), static_cast<int>(look_.height), 0);
            if (bmp) {
                FPDFBitmap_FillRect(bmp, 0, 0, static_cast<int>(look_.width), static_cast<int>(look_.height), 0xFFFFFFFF);
                const double pw = FPDF_GetPageWidthF(page), ph = FPDF_GetPageHeightF(page);
                // Turned if it lies the other way to the paper; made to fit it, in the middle.
                const bool turn = (pw > ph) != (look_.width > look_.height) && pw > 0 && ph > 0;
                const double w = turn ? ph : pw, h = turn ? pw : ph;
                const double scale = w > 0 && h > 0 ? std::min(look_.width / (w / 72.0 * look_.dpi), look_.height / (h / 72.0 * look_.dpi)) : 1.0;
                const int sw = static_cast<int>(w / 72.0 * look_.dpi * std::min(scale, 1.0) + 0.5);
                const int sh = static_cast<int>(h / 72.0 * look_.dpi * std::min(scale, 1.0) + 0.5);
                const int x = (static_cast<int>(look_.width) - sw) / 2, y = (static_cast<int>(look_.height) - sh) / 2;
                FPDF_RenderPageBitmap(bmp, page, x, y, sw, sh, turn ? 1 : 0, FPDF_ANNOT | FPDF_PRINTING);
                const auto* from = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp));
                const int stride = FPDFBitmap_GetStride(bmp);
                for (uint32_t yy = 0; yy < look_.height; ++yy) {
                    const uint8_t* s = from + static_cast<size_t>(yy) * static_cast<size_t>(stride);
                    uint8_t* d = px.data() + static_cast<size_t>(yy) * look_.width * look_.channels;
                    for (uint32_t xx = 0; xx < look_.width; ++xx, s += 4) {        // (BGRx)
                        if (look_.channels == 3) { *d++ = s[2]; *d++ = s[1]; *d++ = s[0]; }
                        else *d++ = static_cast<uint8_t>((s[2] * 54 + s[1] * 183 + s[0] * 19) >> 8);
                    }
                }
                FPDFBitmap_Destroy(bmp);
            }
            FPDF_ClosePage(page);
        }
        out = raster::page(kind_, look_, px.data());
        return true;
    }
    uint32_t pages() const { return look_.pages; }

private:
    FPDF_DOCUMENT    doc_;
    raster::Kind     kind_;
    raster::Page     look_;
    int              first_ = 0, last_ = 0, next_ = 0;
    bool             begun_ = false;
};

int print(const std::string& uri, const std::string& file, const Options& o) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(o.wait_s);
    bool told = false;
    const auto later = [&](const std::string& why) {
        if (std::chrono::steady_clock::now() + std::chrono::seconds(10) >= deadline) return false;
        if (!told) say("waiting " + plain(why));
        told = true;
        std::this_thread::sleep_for(std::chrono::seconds(10));
        return true;
    };
    while (true) {
        Answer raw;
        const auto p = attributes(uri, &raw);
        if (!p) {
            if (later(raw.reached ? "the printer's answer can't be read" : raw.error)) continue;
            say("failed " + plain(raw.reached ? "the printer's answer couldn't be read" : "the printer can't be reached: " + raw.error));
            return 2;
        }
        const bool ranges = p->integer("page-ranges-supported").value_or(0) != 0;
        const bool pages = o.from > 0;
        Way w = wayOf(*p, !(pages && !ranges));          // (pages chosen it can't pick: drawn ourselves)
        if (w.kind == Way::None) { say("failed the printer needs a driver"); return 3; }

        auto m = ipp::request(ipp::PrintJob, g_request++, uri, user());
        m.add(ipp::Group::Operation, ipp::Tag::Name, "job-name", o.title.empty() ? std::string("Document") : o.title.substr(0, 200));
        const raster::Paper& paper = raster::paper(o.paper);
        const bool gray = w.kind != Way::Pdf && (o.mono ? w.gray : !w.color);
        m.add(ipp::Group::Operation, ipp::Tag::MimeType, "document-format",
              std::string(w.kind == Way::Pdf ? "application/pdf" : w.kind == Way::Pwg ? "image/pwg-raster" : "image/urf"));
        if (o.copies > 1) m.add(ipp::Group::Job, ipp::Tag::Integer, "copies", static_cast<int32_t>(std::min(o.copies, 99u)));
        if (p->has("sides-supported", o.sides)) m.add(ipp::Group::Job, ipp::Tag::Keyword, "sides", o.sides);
        if (p->has("media-supported", paper.name)) m.add(ipp::Group::Job, ipp::Tag::Keyword, "media", std::string(paper.name));
        const std::string mode = o.mono ? "monochrome" : "color";
        if (p->has("print-color-mode-supported", mode)) m.add(ipp::Group::Job, ipp::Tag::Keyword, "print-color-mode", mode);
        if (w.kind == Way::Pdf) {
            if (o.fit && p->has("print-scaling-supported", "fit")) m.add(ipp::Group::Job, ipp::Tag::Keyword, "print-scaling", std::string("fit"));
            if (pages && ranges) m.range(ipp::Group::Job, "page-ranges", o.from, std::max(o.from, o.to));
        }

        Body b;
        b.head = ipp::encode(m);
        FPDF_DOCUMENT doc = nullptr;
        std::optional<Pages> drawn;
        int fd = -1;
        if (w.kind == Way::Pdf) {
            fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
            struct stat st{};
            if (fd < 0 || ::fstat(fd, &st) != 0) { say("failed the document can't be read"); return 1; }
            b.fd = fd;
            b.fd_size = st.st_size;
        } else {
            doc = FPDF_LoadDocument(file.c_str(), nullptr);
            if (!doc) { say("failed the document can't be read"); return 1; }
            const uint32_t dpi = dpiOf(w);
            raster::Page look{.width = static_cast<uint32_t>(paper.width_in * dpi + 0.5), .height = static_cast<uint32_t>(paper.height_in * dpi + 0.5),
                              .dpi = dpi, .channels = gray ? 1u : 3u, .two_sided = o.sides != "one-sided",
                              .short_edge = o.sides == "two-sided-short-edge", .pages = 0,
                              .width_pt = paper.width_pt, .height_pt = paper.height_pt, .size_name = paper.name};
            drawn.emplace(doc, w.kind == Way::Pwg ? raster::Kind::Pwg : raster::Kind::Urf, look, o.from, o.to);
            b.more = [&drawn](std::string& out) { return (*drawn)(out); };
        }
        Answer a = post(uri, std::move(b));
        if (fd >= 0) ::close(fd);
        if (doc) FPDF_CloseDocument(doc);
        const auto r = a.reached && a.http == 200 ? ipp::decode(a.body) : std::nullopt;
        if (!r) {
            if (later(a.reached ? "HTTP " + std::to_string(a.http) : a.error)) continue;
            say("failed " + plain(a.reached ? "the printer didn't take it (HTTP " + std::to_string(a.http) + ")" : "the printer can't be reached: " + a.error));
            return 2;
        }
        if (r->code == ipp::kBusy || r->code == ipp::kNotAccepting || r->code == ipp::kTemporary) {
            if (later("the printer is busy")) continue;
            say("failed the printer stayed busy");
            return 1;
        }
        if (!ipp::ok(r->code)) {
            const std::string why = r->text("status-message");
            say("failed " + plain(why.empty() ? "the printer refused it (" + std::to_string(r->code) + ")" : why));
            return 1;
        }
        const auto id = r->integer("job-id");
        say("job " + std::to_string(id.value_or(0)));
        return 0;
    }
}

int job(const std::string& uri, int32_t id) {
    auto m = ipp::request(ipp::GetJobAttributes, g_request++, uri, user());
    m.add(ipp::Group::Operation, ipp::Tag::Integer, "job-id", id);
    m.add(ipp::Group::Operation, ipp::Tag::Keyword, "requested-attributes",
          std::vector<std::string>{"job-state", "job-state-reasons", "job-state-message"});
    Answer raw;
    const auto r = ask(uri, m, &raw);
    if (!r) { say("failed " + plain(raw.reached ? "the printer's answer couldn't be read" : raw.error)); return 2; }
    if (!ipp::ok(r->code)) { say("failed " + plain(r->text("status-message"))); return 1; }
    say("state " + std::to_string(r->integer("job-state").value_or(0)));
    say("reasons " + joinedReasons(*r, "job-state-reasons"));
    say("message " + plain(r->text("job-state-message")));
    auto q = ipp::request(ipp::GetPrinterAttributes, g_request++, uri, user());
    q.add(ipp::Group::Operation, ipp::Tag::Keyword, "requested-attributes", std::vector<std::string>{"printer-state", "printer-state-reasons"});
    if (const auto pr = ask(uri, q)) say("printer-reasons " + joinedReasons(*pr, "printer-state-reasons"));
    return 0;
}

bool printerUri(const std::string& s) { return s.starts_with("ipp://") || s.starts_with("ipps://"); }

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() < 2 || !printerUri(a[1])) {
        std::fprintf(stderr, "usage: xprint state URI | print URI FILE [options] | job URI N\n");
        return 64;
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    const std::string& uri = a[1];
    if (a[0] == "state" && a.size() == 2) return state(uri);
    if (a[0] == "job" && a.size() == 3) return job(uri, static_cast<int32_t>(std::strtol(a[2].c_str(), nullptr, 10)));
    if (a[0] != "print" || a.size() < 3) return 64;
    Options o;
    for (size_t i = 3; i < a.size(); ++i) {
        const auto value = [&]() -> std::string { return i + 1 < a.size() ? a[++i] : std::string{}; };
        if (a[i] == "--copies") o.copies = static_cast<uint32_t>(std::clamp(std::atoi(value().c_str()), 1, 99));
        else if (a[i] == "--paper") o.paper = static_cast<uint32_t>(std::clamp(std::atoi(value().c_str()), 0, 3));
        else if (a[i] == "--sides") {
            o.sides = value();
            if (o.sides != "one-sided" && o.sides != "two-sided-long-edge" && o.sides != "two-sided-short-edge") return 64;
        }
        else if (a[i] == "--mono") o.mono = true;
        else if (a[i] == "--fit") o.fit = true;
        else if (a[i] == "--title") o.title = plain(value());
        else if (a[i] == "--wait") o.wait_s = std::clamp(std::atoi(value().c_str()), 0, 3600);
        else if (a[i] == "--pages") {
            const std::string r = value();
            const size_t dash = r.find('-');
            o.from = std::max(0, std::atoi(r.substr(0, dash).c_str()));
            o.to = dash == std::string::npos ? o.from : std::max(o.from, std::atoi(r.substr(dash + 1).c_str()));
        } else return 64;
    }
    FPDF_LIBRARY_CONFIG c{};
    c.version = 2;
    FPDF_InitLibraryWithConfig(&c);
    const int rc = print(uri, a[2], o);
    FPDF_DestroyLibrary();
    return rc;
}
