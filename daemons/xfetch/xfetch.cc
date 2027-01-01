// xfetch — does the network fetches sandboxed apps can't (com.freebsdx.Fetch).
//
// The compositor checks each app's request against its host allowlist
// (xserver/fetch_policy.h) and relays it here; xfetch fetches it (re-checking
// the host is one the policy knows, so it is never an open proxy), keeps a
// disk cache for cacheable hosts (map tiles), and answers with the body in a
// read-only anonymous shared-memory fd. It only moves bytes: decoding (PNG,
// JSON) stays in the sandboxed app. The files of the Browser's pages are kept between
// visits as their servers allow (web_cache.h).
#include "xserver/told_url.h"
#include "web_cache.h"
#include "site_database.h"
#include "site_storage.h"

#include "shared/aside.h"
#include "shared/idn.h"
#include "shared/logger.h"
#include "shared/app_data.h"
#include "shared/protocol.h"
#include "shared/web_identity.h"
#include "shared/fetch_stream.h"
#include "shared/web_socket_stream.h"
#include "xserver/crash_handler.h"
#include "xserver/fetch_policy.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"

#include <algorithm>
#include <vector>
#include <curl/curl.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <map>
#include <fcntl.h>
#include <poll.h>
#include <sys/capsicum.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <deque>
#include <string>
#include <thread>
#include <utility>

namespace fs = std::filesystem;
using namespace fbx;

namespace {

constexpr size_t kMaxCached    = 8u << 20;       // cache entries are tiles; anything larger isn't cached
constexpr long   kTimeoutSec   = 15;
constexpr time_t kCacheMaxAge  = 7 * 24 * 3600;  // tiles: a week (OSM tile usage policy)
constexpr const char* kUserAgent = "FreeBSD-X/1.0 (xfetch; +https://github.com/freebsd-x)";

std::shared_ptr<xserver::IpcSocket> g_sock;
std::mutex                          g_send_mu;
fs::path                            g_cache_dir;
xfetch::WebCache                    g_kept;        // the pages' files
xfetch::SiteStorage                 g_site_storage;   // localStorage
xfetch::SiteDatabases               g_site_databases;   // IndexedDB: used with this held
std::mutex                          g_site_databases_mu;

// Requests queue here for the network thread, which runs every transfer in
// ONE curl multi handle: requests to a host share its connection (HTTP/2
// streams, multiplexed), so a screenful of map tiles costs one TLS handshake
// and arrives about as fast as the server sends them. (One easy handle per
// request paid a handshake per tile; six pooled ones still took ~2x longer.)
struct Job {
    uint32_t txn;
    std::string url;
    bool web;
    std::chrono::steady_clock::time_point queued;
    bool cookies = false;        // send and keep them (web only)
    bool post = false;           // a form's POST (web only)
    std::string content_type, body;
    bool script = false;         // a script's request (web only): method, headers, body
    std::string method;
    std::vector<std::string> headers;   // "Name: value", checked by the compositor
    // A request with cookies is the site's whose process asked (the compositor saw to
    // that): its redirects are followed here, one at a time, and a step to any other
    // site goes without them. curl's own following would send that site's cookies too,
    // and the page asking would read what it answered.
    std::string cookie_site;
    int hops = 0;
    bool app_host = false;       // one its manifest names and the user allowed (the compositor checked)
    bool doc_cookie = false;     // document.cookie (web, cookies): `body` is "R" or "W<cookie>"
    bool doc_storage = false;    // localStorage (web, cookies): `body` is "R" or "W<changes>"
    bool doc_database = false;   // IndexedDB (web, cookies): `body` is the request (databaseThread's, not the network's)
    bool clear_cookies = false;  // every cookie forgotten (the compositor's, for the Browser's settings)
    uint32_t language = 0;       // which the site's asked for (web, shared/web_identity.h)
    bool clear_kept = false;     // the pages' files kept, all removed (the same)
    // A page's file (web): the site whose page it's for (the compositor's word), and it may
    // come from those kept, and be kept. Empty: neither.
    std::string keep_for;
    bool navigate = false;       // a page gone to (web): a file to keep is answered Download
    // A download (web): the file it's written to, the compositor's (see kFetchDownload).
    std::shared_ptr<xserver::UniqueFd> download;
    bool stream = false;         // a script's request whose answer may go as it arrives (kFetchStream)
};
const bool g_trace = std::getenv("FBX_FETCH_TRACE") != nullptr;   // per-request timing to the log
std::mutex              g_jobs_mu;
std::deque<Job>         g_jobs;
std::atomic<CURLM*>     g_multi{nullptr};   // set once the network thread is up

// Cache file name: FNV-1a 64 of the URL, in hex.
std::string cacheName(const std::string& url) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : url) { h ^= c; h *= 1099511628211ull; }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

bool readCache(const std::string& url, std::string& body) {
    if (g_cache_dir.empty()) return false;
    fs::path p = g_cache_dir / cacheName(url);
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMaxCached) return false;
    if (std::time(nullptr) - st.st_mtime > kCacheMaxAge) return false;
    std::ifstream f(p, std::ios::binary);
    body.assign(std::istreambuf_iterator<char>(f), {});
    return static_cast<bool>(f) || f.eof();
}

void writeCache(const std::string& url, const std::string& body) {
    if (g_cache_dir.empty()) return;
    fs::path p = g_cache_dir / cacheName(url);
    fs::path tmp = p; tmp += ".tmp" + std::to_string(::getpid()) + "-" +
                             std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(body.data(), static_cast<std::streamsize>(body.size()));
        f.close();                                       // (only now is it known: a full disk kept half a tile for a week)
        if (!f) { std::error_code ec; fs::remove(tmp, ec); return; }
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);   // atomic: a reader never sees half a tile
    if (ec) fs::remove(tmp, ec);
}

// A body being received, and the most its rule allows (fetch_policy max_bytes).
struct Sink { std::string data; size_t limit = 0; };

size_t onData(char* p, size_t sz, size_t n, void* ud) {
    auto* sink = static_cast<Sink*>(ud);
    if (sink->data.size() + sz * n > sink->limit) return 0;   // aborts the transfer
    sink->data.append(p, sz * n);
    return sz * n;
}

// Options for one transfer (its body accumulates in *sink).
void setOptions(CURL* c, const std::string& url, Sink* sink) {
    curl_easy_setopt(c, CURLOPT_URL, shared::idn::urlToAscii(url).c_str());   // (한국.kr → xn--3e0b707e.kr: our own, not libidn2)
    curl_easy_setopt(c, CURLOPT_USERAGENT, kUserAgent);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onData);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, sink);
    // No redirects: a redirect could lead off the allowlisted host.
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, kTimeoutSec);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(sink->limit));
    curl_easy_setopt(c, CURLOPT_PIPEWAIT, 1L);   // wait to multiplex rather than open another connection
}

// Browsing: the extra rules for a kFetchWeb transfer.
// Refuses, as it connects, anything on this machine or the local network, so neither a
// link nor a redirect can reach them. (Tests serve their pages locally and say so.)
curl_socket_t openPublicSocket(void*, curlsocktype, struct curl_sockaddr* addr) {
    static const bool allow_local = std::getenv("FBX_TEST_WEB_LOCAL") != nullptr;
    if (!allow_local && xserver::fetch_policy::isPrivateAddress(&addr->addr)) return CURL_SOCKET_BAD;
    return ::socket(addr->family, addr->socktype, addr->protocol);
}

// ── Missing intermediates ───────────────────────────────────────────────────────
// A server that sends its certificate without the one that signed it (kakaobank.com):
// browsers fetch that one from where the certificate says it's published (its Authority
// Information Access "CA issuers" URL) and verify again. It only helps build the chain:
// the chain must still end at a root we trust.
constexpr size_t kMaxIssuerBytes = 64 * 1024;
constexpr int kMaxIssuerHops = 3;

size_t onIssuerData(char* p, size_t sz, size_t n, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    if (out->size() + sz * n > kMaxIssuerBytes) return 0;
    out->append(p, sz * n);
    return sz * n;
}

// The certificate published at `url` (DER, or PEM), fetched once and remembered.
X509* issuerAt(const std::string& url) {
    static std::mutex mu;
    static std::map<std::string, std::string> fetched;   // url -> its bytes ("" if none)
    std::string bytes;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (const auto it = fetched.find(url); it != fetched.end()) bytes = it->second;
        else bytes = "\x01";   // not yet
    }
    if (bytes == "\x01") {
        bytes.clear();
        if (CURL* c = curl_easy_init()) {
            curl_easy_setopt(c, CURLOPT_URL, shared::idn::urlToAscii(url).c_str());   // (한국.kr → xn--3e0b707e.kr: our own, not libidn2)
            curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
            curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
            curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, openPublicSocket);
            curl_easy_setopt(c, CURLOPT_TIMEOUT, 5L);
            curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(c, CURLOPT_USERAGENT, kUserAgent);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onIssuerData);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &bytes);
            long status = 0;
            if (curl_easy_perform(c) != CURLE_OK || (curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status), status != 200)) bytes.clear();
            curl_easy_cleanup(c);
        }
        std::lock_guard<std::mutex> lk(mu);
        fetched[url] = bytes;
    }
    if (bytes.empty()) return nullptr;
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    if (X509* x = d2i_X509(nullptr, &p, static_cast<long>(bytes.size()))) return x;
    BIO* bio = BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size()));
    X509* x = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    if (bio) BIO_free(bio);
    return x;
}

// Where a certificate says the one that signed it is published (http or https only).
std::string caIssuersUrl(X509* cert) {
    std::string url;
    auto* aia = static_cast<AUTHORITY_INFO_ACCESS*>(X509_get_ext_d2i(cert, NID_info_access, nullptr, nullptr));
    if (!aia) return url;
    for (int i = 0; i < sk_ACCESS_DESCRIPTION_num(aia) && url.empty(); ++i) {
        const ACCESS_DESCRIPTION* ad = sk_ACCESS_DESCRIPTION_value(aia, i);
        if (OBJ_obj2nid(ad->method) != NID_ad_ca_issuers || ad->location->type != GEN_URI) continue;
        const ASN1_IA5STRING* s = ad->location->d.uniformResourceIdentifier;
        std::string u(reinterpret_cast<const char*>(s->data), static_cast<size_t>(s->length));
        if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) url = std::move(u);
    }
    AUTHORITY_INFO_ACCESS_free(aia);
    return url;
}

int verifyFetchingIssuers(X509_STORE_CTX* ctx, void*) {
    if (X509_verify_cert(ctx) == 1) return 1;
    const auto missing = [](int e) { return e == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY || e == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT; };
    if (!missing(X509_STORE_CTX_get_error(ctx))) return 0;
    X509* leaf = X509_STORE_CTX_get0_cert(ctx);
    STACK_OF(X509)* extra = sk_X509_new_null();
    if (!extra) return 0;
    if (const STACK_OF(X509)* sent = X509_STORE_CTX_get0_untrusted(ctx))
        for (int i = 0; i < sk_X509_num(sent); ++i) {
            X509_up_ref(sk_X509_value(sent, i));
            sk_X509_push(extra, sk_X509_value(sent, i));
        }
    // The one whose signer is missing (a reference of our own, as each try's context goes).
    X509* lacking = X509_STORE_CTX_get_current_cert(ctx);
    if (!lacking) lacking = leaf;
    X509_up_ref(lacking);
    int ok = 0;
    for (int hop = 0; hop < kMaxIssuerHops && lacking && !ok; ++hop) {
        const std::string url = caIssuersUrl(lacking);
        X509_free(lacking);
        lacking = nullptr;
        X509* issuer = url.empty() ? nullptr : issuerAt(url);
        if (!issuer) break;
        sk_X509_push(extra, issuer);
        X509_STORE_CTX* again = X509_STORE_CTX_new();
        if (!again) break;
        if (X509_STORE_CTX_init(again, X509_STORE_CTX_get0_store(ctx), leaf, extra) == 1) {
            X509_VERIFY_PARAM_set1(X509_STORE_CTX_get0_param(again), X509_STORE_CTX_get0_param(ctx));   // the host name too
            ok = X509_verify_cert(again) == 1;
            const int e = X509_STORE_CTX_get_error(again);
            if (!ok) X509_STORE_CTX_set_error(ctx, e);
            if (!ok && missing(e) && (lacking = X509_STORE_CTX_get_current_cert(again))) X509_up_ref(lacking);
        }
        X509_STORE_CTX_free(again);
    }
    if (lacking) X509_free(lacking);
    sk_X509_pop_free(extra, X509_free);
    if (ok) X509_STORE_CTX_set_error(ctx, X509_V_OK);
    return ok;
}

CURLcode onSslContext(CURL*, void* ssl_ctx, void*) {
    SSL_CTX_set_cert_verify_callback(static_cast<SSL_CTX*>(ssl_ctx), verifyFetchingIssuers, nullptr);
    return CURLE_OK;
}

void setWebOptions(CURL* c) {
    curl_easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, onSslContext);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");   // whatever curl can decompress
    curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, openPublicSocket);
    curl_easy_setopt(c, CURLOPT_USERAGENT, shared::kWebUserAgent);
    // A page's many pictures share one HTTP/2 connection, each waiting its turn: a stalled
    // transfer gives up, not one still coming (velog's 30 large thumbnails ran past a
    // 15 s total and failed with their status already 200).
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, kTimeoutSec);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 256L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, kTimeoutSec);
}

// The body in a sealed-for-reading anonymous shm object.
int bodyFd(const std::string& body) {
    int fd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (::ftruncate(fd, static_cast<off_t>(body.size())) != 0) { ::close(fd); return -1; }
    if (!body.empty()) {   // shm objects are filled by mapping them, not write(2)
        void* p = ::mmap(nullptr, body.size(), PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { ::close(fd); return -1; }
        std::memcpy(p, body.data(), body.size());
        ::munmap(p, body.size());
    }
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_READ, CAP_SEEK, CAP_FSTAT, CAP_MMAP_R);
    (void)cap_rights_limit(fd, &rights);   // the app can read it, never write it back
    return fd;
}

void reply(uint32_t txn, const shared::FetchReply& r, int fd) {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    m.transaction_id_ = txn;
    std::strncpy(m.service_name_, "com.freebsdx.Fetch", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::ProviderReply);
    std::memcpy(m.payload_, &r, sizeof(r));
    std::lock_guard<std::mutex> lk(g_send_mu);
    (void)g_sock->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd);
}

void sendProgress(uint32_t txn, uint64_t total) {
    shared::FetchReply r{};
    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
    r.size_ = total;
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    m.transaction_id_ = txn;
    std::strncpy(m.service_name_, "com.freebsdx.Fetch", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::ProviderProgress);
    std::memcpy(m.payload_, &r, sizeof(r));
    std::lock_guard<std::mutex> lk(g_send_mu);
    (void)g_sock->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

// Answer one request: the body (if ok) goes in a read-only shm fd.
// (`why` it failed, for the log: curl's words for it, which name no address.)
void finish(const Job& job, shared::FetchReply r, const std::string& body,
            std::chrono::steady_clock::time_point started, const char* why = nullptr) {
    int fd = -1;
    if ((r.status_ == static_cast<int32_t>(shared::FetchStatus::Ok) && !job.download) ||
        r.status_ == static_cast<int32_t>(shared::FetchStatus::Download)) {
        fd = bodyFd(body);
        if (fd < 0) r.status_ = static_cast<int32_t>(shared::FetchStatus::NetworkError);
        else r.size_ = body.size();
    }
    if (r.status_ != static_cast<int32_t>(shared::FetchStatus::Ok))
        LOG_INFO("{} → status {} (HTTP {}){}{}", xserver::toldUrl(job.url, job.web), r.status_, r.http_status_,
                 why ? ": " : "", why ? why : "");
    reply(job.txn, r, fd);
    if (fd >= 0) ::close(fd);
    if (g_trace) {
        using ms = std::chrono::milliseconds;
        const auto end = std::chrono::steady_clock::now();
        LOG_INFO("trace {} waited {} ms, took {} ms{}", job.url,
                 std::chrono::duration_cast<ms>(started - job.queued).count(),
                 std::chrono::duration_cast<ms>(end - started).count(),
                 job.doc_cookie ? " (cookie)" : r.from_cache_ ? " (cache)" : "");   // (cookie: the page's document.cookie, no request)
    }
}

// Pages' databases, on a thread of their own: a large one read or written holds up no
// page's files.
std::mutex              g_database_jobs_mu;
std::condition_variable g_database_wake;
std::deque<Job>         g_database_jobs;
void databaseThread() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g_database_jobs_mu);
            g_database_wake.wait(lk, [] { return !g_database_jobs.empty(); });
            job = std::move(g_database_jobs.front());
            g_database_jobs.pop_front();
        }
        const auto started = std::chrono::steady_clock::now();
        std::optional<std::string> answer;
        {
            std::lock_guard<std::mutex> lk(g_site_databases_mu);
            answer = g_site_databases.ask(job.url, job.body);
        }
        shared::FetchReply r{};
        r.status_ = static_cast<int32_t>(answer ? shared::FetchStatus::Ok : shared::FetchStatus::Unavailable);
        r.http_status_ = answer ? 200 : 0;
        finish(job, r, answer ? job.url + "\ntext/plain\n" + *answer : std::string{}, started);
    }
}

struct Transfer {
    Job         job;
    std::optional<xfetch::KeptFile> kept;   // the one kept, its server asked whether it's still good
    Sink        body;
    bool        cacheable = false;
    std::chrono::steady_clock::time_point started;
    curl_slist* headers = nullptr;   // a POST's content type, a script's headers
    std::string response_headers;    // a script's request: the last response's, as "name: value\r\n"
    CURL*       curl = nullptr;
    // A page gone to: what its response says it is, and whether that's a file to keep.
    std::string type, disposition, length;
    bool        is_file = false;
    // A download: bytes written, the whole size told, when the file was last looked at.
    uint64_t    written = 0;
    curl_off_t  told_total = 0;
    std::chrono::steady_clock::time_point looked;
    bool        write_failed = false;
    // A script's answer going as it arrives (job.stream), once its body has begun; or
    // not after all (a redirect's own body, no socket to be had).
    std::shared_ptr<struct Stream> stream;
    bool        stream_off = false;
};

// A page's file among the kept: what a reply holds depends on how it was asked for (a
// script's request has the headers too), and what a server sends may on the cookies.
xfetch::WebKey keptKey(const Job& job) {
    return {job.keep_for, job.url, std::string(job.script ? "script" : "plain") + (job.cookies ? "+cookies" : "")};
}

// What the last response said, for whether to keep it.
xfetch::Said saidBy(CURL* c) {
    const auto header = [c](const char* name) {
        std::string all;
        curl_header* h = nullptr;
        for (size_t i = 0; curl_easy_header(c, name, i, CURLH_HEADER, -1, &h) == CURLHE_OK; ++i) {
            if (i) all += ", ";
            all += h->value;
            if (i + 1 >= h->amount) break;
        }
        return all;
    };
    const auto one = [c](const char* name) {
        curl_header* h = nullptr;
        return curl_easy_header(c, name, 0, CURLH_HEADER, -1, &h) == CURLHE_OK ? std::string(h->value) : std::string{};
    };
    xfetch::Said s;
    s.cache_control = header("Cache-Control");
    s.vary = header("Vary");
    s.pragma = one("Pragma");
    s.expires = one("Expires");
    s.date = one("Date");
    s.age = one("Age");
    s.etag = one("ETag");
    s.last_modified = one("Last-Modified");
    s.content_type = one("Content-Type");
    s.set_cookie = !one("Set-Cookie").empty();
    return s;
}

// Whether a response is a file to keep rather than a page to show: an attachment, or a
// type the engine doesn't show (it shows text, HTML and XML, JSON and scripts, pictures).
bool isFileToKeep(std::string type, const std::string& disposition) {
    std::string d = disposition.substr(0, disposition.find(';'));
    for (char& ch : d) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (d.find("attachment") != std::string::npos) return true;
    type = type.substr(0, type.find(';'));
    std::erase_if(type, [](char ch) { return ch == ' ' || ch == '\t'; });
    for (char& ch : type) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (type.empty() || type.starts_with("text/") || type.starts_with("image/")) return false;
    for (const char* shown : {"html", "xml", "json", "javascript", "ecmascript"})
        if (type.find(shown) != std::string::npos) return false;
    return true;
}

// Whether a Content-Disposition says it's an attachment (to keep, not to show).
bool isAttachment(const std::string& disposition) {
    std::string d = disposition.substr(0, disposition.find(';'));
    for (char& ch : d) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return d.find("attachment") != std::string::npos;
}

// The file name a Content-Disposition gives (filename*=UTF-8'' first), or "".
std::string dispositionName(const std::string& d) {
    const auto unpercent = [](const std::string& in) {
        std::string out;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
                out += static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16));
                i += 2;
            } else {
                out += in[i];
            }
        }
        return out;
    };
    std::string lower = d;
    for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (size_t at = lower.find("filename*="); at != std::string::npos) {
        std::string v = d.substr(at + 10);
        v = v.substr(0, v.find(';'));
        if (size_t q = v.find("''"); q != std::string::npos) return unpercent(v.substr(q + 2));
    }
    if (size_t at = lower.find("filename="); at != std::string::npos) {
        std::string v = d.substr(at + 9);
        if (v.starts_with('"')) {
            const size_t end = v.find('"', 1);
            return v.substr(1, end == std::string::npos ? std::string::npos : end - 1);
        }
        v = v.substr(0, v.find(';'));
        while (!v.empty() && (v.back() == ' ' || v.back() == '\r' || v.back() == '\n')) v.pop_back();
        return v;
    }
    return {};
}

// A page gone to: its response's headers, until they say it's a file to keep, which
// ends the transfer there (the Browser asks for it again as a download).
size_t onPageHeader(char* p, size_t sz, size_t n, void* ud) {
    auto* t = static_cast<Transfer*>(ud);
    std::string line(p, sz * n);
    if (line.rfind("HTTP/", 0) == 0) {
        t->type.clear();
        t->disposition.clear();
        t->length.clear();
        return sz * n;
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line.empty()) {   // the end of one response's headers
        long code = 0;
        curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 200 && code < 300 && isFileToKeep(t->type, t->disposition)) {
            t->is_file = true;
            return 0;   // stops it
        }
        return sz * n;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos) return sz * n;
    std::string name = line.substr(0, colon);
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    std::string value = line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
    if (name == "content-type") t->type = value;
    else if (name == "content-disposition") t->disposition = value;
    else if (name == "content-length") t->length = value;
    return sz * n;
}

// A download's body, into its file as it comes (a redirect's or an error's isn't kept).
size_t onDownloadData(char* p, size_t sz, size_t n, void* ud) {
    auto* t = static_cast<Transfer*>(ud);
    long code = 0;
    curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &code);
    if (code < 200 || code >= 300) return sz * n;
    size_t done = 0;
    while (done < sz * n) {
        const ssize_t w = ::write(t->job.download->get(), p + done, sz * n - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            t->write_failed = true;   // (the disk full)
            return 0;
        }
        done += static_cast<size_t>(w);
    }
    t->written += done;
    return done;
}

void sendProgress(uint32_t txn, uint64_t total);

// A download going on: its whole size told once it's known; stopped once its file is
// gone from the folder (cancelled).
int onDownloadProgress(void* ud, curl_off_t dltotal, curl_off_t, curl_off_t, curl_off_t) {
    auto* t = static_cast<Transfer*>(ud);
    if (dltotal > 0 && dltotal != t->told_total) {
        t->told_total = dltotal;
        sendProgress(t->job.txn, static_cast<uint64_t>(dltotal));
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - t->looked >= std::chrono::milliseconds(500)) {
        t->looked = now;
        struct stat st{};
        if (::fstat(t->job.download->get(), &st) != 0 || st.st_nlink == 0) return 1;   // stops it
    }
    return 0;
}

// A script's answer sent as it arrives (kFetchStream, shared/fetch_stream.h): our end of
// the stream, never waited on. What the reader hasn't taken yet is held here, and past
// kStreamHeld the transfer is paused till it has; a reader that's gone stops it. All of
// this is the network thread's.
struct Stream {
    xserver::UniqueFd fd;
    std::string pending;        // framed, from `at` on not yet written
    size_t      at = 0;
    bool        broken = false; // the reader closed its end
    bool        ended = false;  // 'E' or 'F' is in: closed once it's written
    CURL*       paused = nullptr;
    [[nodiscard]] size_t held() const noexcept { return pending.size() - at; }
};
constexpr size_t kStreamHeld = 4u << 20, kStreamResume = 1u << 20;
std::vector<std::shared_ptr<Stream>> g_streams;   // those with a transfer going, or bytes still to write

void flushStream(Stream& s) {
    while (!s.broken && s.at < s.pending.size()) {
        const ssize_t n = ::send(s.fd.get(), s.pending.data() + s.at, s.pending.size() - s.at, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) {
            s.broken = true;
            break;
        }
        s.at += static_cast<size_t>(n);
    }
    if (s.broken || s.at == s.pending.size()) {
        s.pending.clear();
        s.at = 0;
    } else if (s.at > (1u << 20)) {
        s.pending.erase(0, s.at);
        s.at = 0;
    }
}

// The stream made and handed over with the reply, the response's head first on it.
bool openStream(Transfer& t, long code) {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) return false;
    xserver::UniqueFd ours(pair[0]), theirs(pair[1]);
    const int room = 1 << 20;
    (void)::setsockopt(ours.get(), SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
    (void)::setsockopt(theirs.get(), SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_READ, CAP_EVENT, CAP_FCNTL, CAP_FSTAT, CAP_GETSOCKOPT, CAP_SETSOCKOPT, CAP_SHUTDOWN);
    (void)cap_rights_limit(theirs.get(), &rights);   // the page's process reads it, and no more
    char* final_url = nullptr;
    char* content_type = nullptr;
    curl_easy_getinfo(t.curl, CURLINFO_EFFECTIVE_URL, &final_url);
    curl_easy_getinfo(t.curl, CURLINFO_CONTENT_TYPE, &content_type);
    auto s = std::make_shared<Stream>();
    s->fd = std::move(ours);
    s->pending = shared::fetch_stream::frame('H', std::string(final_url ? final_url : t.job.url.c_str()) + "\n" + (content_type ? content_type : "") + "\n" +
                                                      std::to_string(t.response_headers.size()) + "\n" + t.response_headers);
    shared::FetchReply r{};
    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
    r.http_status_ = static_cast<uint32_t>(code);
    r.streamed_ = 1;
    reply(t.job.txn, r, theirs.get());
    t.stream = s;
    g_streams.push_back(std::move(s));
    return true;
}

// A streamed answer's body as it comes (the whole answer's limit holds for it too).
size_t onStreamData(char* p, size_t sz, size_t n, void* ud) {
    auto* t = static_cast<Transfer*>(ud);
    if (!t->stream && !t->stream_off) {
        long code = 0;
        curl_easy_getinfo(t->curl, CURLINFO_RESPONSE_CODE, &code);
        // (A redirect followed here, a step at a time: its own body is no answer yet.)
        if ((!t->job.cookie_site.empty() && code >= 300 && code < 400) || !openStream(*t, code)) t->stream_off = true;
    }
    if (!t->stream) return onData(p, sz, n, &t->body);
    Stream& s = *t->stream;
    flushStream(s);
    if (s.broken) return 0;   // aborts the transfer
    if (s.held() > kStreamHeld) {
        s.paused = t->curl;
        return CURL_WRITEFUNC_PAUSE;   // (given again once there's room)
    }
    if (t->written + sz * n > t->body.limit) return 0;
    t->written += sz * n;
    shared::fetch_stream::appendData(s.pending, std::string_view(p, sz * n));
    flushStream(s);
    return s.broken ? 0 : sz * n;
}

// A response header line, for a script's request. A redirect's headers are dropped
// when the next status line comes; Set-Cookie never reaches a script.
size_t onHeader(char* p, size_t sz, size_t n, void* ud) {
    auto* out = static_cast<std::string*>(ud);
    std::string line(p, sz * n);
    if (line.rfind("HTTP/", 0) == 0) {
        out->clear();
        return sz * n;
    }
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    const size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return sz * n;
    std::string name = line.substr(0, colon);
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (name == "set-cookie" || name == "set-cookie2") return sz * n;
    std::string value = line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
    if (out->size() < 256 * 1024) *out += name + ": " + value + "\r\n";
    return sz * n;
}

// Cookies: curl's own engine, one jar shared by the transfers that may use it, kept in
// a file only the user can read. Session cookies are written too, so a sign-in lasts
// until the site ends it. Everything here runs on the network thread.
fs::path g_cookie_file;
CURLSH* g_cookies = nullptr;
CURL* g_cookie_jar = nullptr;   // a handle that never transfers: it loads and writes the file
bool g_cookies_dirty = false;
std::chrono::steady_clock::time_point g_cookies_written;

// The jar is shared by the network thread's transfers and each WebSocket's thread (whose
// handshakes send and keep a site's cookies too): curl locks it around each use.
std::mutex g_share_locks[CURL_LOCK_DATA_LAST];

void openCookies() {
    if (g_cookie_file.empty()) return;
    g_cookies = curl_share_init();
    curl_share_setopt(g_cookies, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(g_cookies, CURLSHOPT_LOCKFUNC, +[](CURL*, curl_lock_data d, curl_lock_access, void*) { g_share_locks[d].lock(); });
    curl_share_setopt(g_cookies, CURLSHOPT_UNLOCKFUNC, +[](CURL*, curl_lock_data d, void*) { g_share_locks[d].unlock(); });
    g_cookie_jar = curl_easy_init();
    if (!g_cookies || !g_cookie_jar) return;
    curl_easy_setopt(g_cookie_jar, CURLOPT_SHARE, g_cookies);
    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIEFILE, g_cookie_file.c_str());
    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIEJAR, g_cookie_file.c_str());
    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIELIST, "RELOAD");
}

void writeCookies(bool now = false) {
    const auto t = std::chrono::steady_clock::now();
    if (!g_cookie_jar || !g_cookies_dirty || (!now && t - g_cookies_written < std::chrono::seconds(3))) return;
    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIELIST, "FLUSH");
    std::error_code ec;
    fs::permissions(g_cookie_file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
    g_cookies_dirty = false;
    g_cookies_written = t;
}

// document.cookie, from curl's jar, as a browser has it: what a script at `url` may
// read (not HttpOnly, not Secure over http, not expired, its host and path), or one
// cookie it sets (its own host or a domain of its site, never over an HttpOnly one).
std::string lowerAscii(std::string v) {
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v;
}
std::string trimmed(std::string_view v) {
    const size_t b = v.find_first_not_of(" \t"), e = v.find_last_not_of(" \t");
    return b == std::string_view::npos ? std::string{} : std::string(v.substr(b, e - b + 1));
}
struct JarCookie {
    bool http_only = false, tail = false, secure = false;
    std::string domain, path, name, value;
    long long expires = 0;
};
std::vector<JarCookie> jarCookies() {
    std::vector<JarCookie> out;
    curl_slist* list = nullptr;
    if (!g_cookie_jar || curl_easy_getinfo(g_cookie_jar, CURLINFO_COOKIELIST, &list) != CURLE_OK) return out;
    for (curl_slist* l = list; l; l = l->next) {
        std::string_view line = l->data;
        JarCookie c;
        if (line.starts_with("#HttpOnly_")) {
            c.http_only = true;
            line.remove_prefix(10);
        }
        std::vector<std::string_view> f;
        size_t at = 0;
        while (f.size() < 6) {
            const size_t tab = line.find('\t', at);
            if (tab == std::string_view::npos) break;
            f.push_back(line.substr(at, tab - at));
            at = tab + 1;
        }
        if (f.size() != 6) continue;
        c.domain = lowerAscii(std::string(f[0]));
        if (c.domain.starts_with('.')) c.domain.erase(0, 1);
        c.tail = f[1] == "TRUE";
        c.path = std::string(f[2]);
        c.secure = f[3] == "TRUE";
        c.expires = std::strtoll(std::string(f[4]).c_str(), nullptr, 10);
        c.name = std::string(f[5]);
        c.value = std::string(line.substr(at));
        out.push_back(std::move(c));
    }
    curl_slist_free_all(list);
    return out;
}
struct PageAddress {
    bool https = false;
    std::string host, path;
};
PageAddress pageAddress(const std::string& url) {
    PageAddress a;
    const size_t s = url.find("://");
    if (s == std::string::npos) return a;
    a.https = lowerAscii(url.substr(0, s)) == "https";
    const size_t end = url.find_first_of("/?#", s + 3);
    std::string authority = url.substr(s + 3, end == std::string::npos ? std::string::npos : end - s - 3);
    a.host = lowerAscii(authority.substr(0, authority.find(':')));
    a.path = end != std::string::npos && url[end] == '/' ? url.substr(end, url.find_first_of("?#", end) - end) : "/";
    return a;
}
bool domainMatches(const std::string& host, const std::string& d) {
    return host == d || (host.size() > d.size() && host.ends_with(d) && host[host.size() - d.size() - 1] == '.');
}
std::string readDocCookie(const std::string& url) {
    const PageAddress a = pageAddress(url);
    const long long now = static_cast<long long>(std::time(nullptr));
    std::vector<JarCookie> shown;
    for (JarCookie& c : jarCookies()) {
        if (c.http_only || (c.secure && !a.https) || (c.expires && c.expires <= now)) continue;
        if (c.tail ? !domainMatches(a.host, c.domain) : a.host != c.domain) continue;
        const bool under = a.path.starts_with(c.path) && (c.path.size() == a.path.size() || c.path.ends_with('/') || a.path[c.path.size()] == '/');
        if (under) shown.push_back(std::move(c));
    }
    std::stable_sort(shown.begin(), shown.end(), [](const JarCookie& x, const JarCookie& y) { return x.path.size() > y.path.size(); });
    std::string out;
    for (const JarCookie& c : shown) {
        if (!out.empty()) out += "; ";
        out += c.name.empty() ? c.value : c.name + "=" + c.value;
    }
    return out;
}
void writeDocCookie(const std::string& url, std::string_view text) {
    const PageAddress a = pageAddress(url);
    if (a.host.empty() || text.size() > 4096) return;
    for (char ch : text)
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) return;   // no tabs, no new lines: one field each
    std::vector<std::string> parts;
    for (size_t at = 0;;) {
        const size_t semi = text.find(';', at);
        parts.push_back(trimmed(text.substr(at, semi == std::string_view::npos ? std::string_view::npos : semi - at)));
        if (semi == std::string_view::npos) break;
        at = semi + 1;
    }
    const size_t eq = parts[0].find('=');
    const std::string name = eq == std::string::npos ? std::string{} : trimmed(parts[0].substr(0, eq));
    const std::string value = trimmed(eq == std::string::npos ? parts[0] : parts[0].substr(eq + 1));
    if (name.empty()) return;   // a nameless cookie: curl's jar has no place for it
    std::string path = a.path.substr(0, std::max<size_t>(1, a.path.rfind('/')));   // its directory, by default
    std::string domain;
    bool secure = false;
    long long expires = 0;   // for the session
    bool max_age = false;
    const long long now = static_cast<long long>(std::time(nullptr));
    for (size_t i = 1; i < parts.size(); ++i) {
        const size_t e = parts[i].find('=');
        const std::string k = lowerAscii(trimmed(parts[i].substr(0, e)));
        const std::string v = e == std::string::npos ? std::string{} : trimmed(parts[i].substr(e + 1));
        if (k == "path" && v.starts_with('/')) path = v;
        else if (k == "secure") secure = true;
        else if (k == "max-age" && !v.empty()) {
            char* end = nullptr;
            const long long secs = std::strtoll(v.c_str(), &end, 10);
            if (*end) continue;
            max_age = true;
            expires = secs <= 0 ? 1 : now + std::min(secs, 400LL * 86400);
        } else if (k == "expires" && !max_age) {
            const time_t t = curl_getdate(v.c_str(), nullptr);
            if (t != -1) expires = t <= now ? 1 : static_cast<long long>(t);
        } else if (k == "domain" && !v.empty()) {
            domain = lowerAscii(v);
            if (domain.starts_with('.')) domain.erase(0, 1);
        }
    }
    if (secure && !a.https) return;
    if (!domain.empty()) {
        // Its own host or a domain of its site above it, not a public suffix.
        if (!domainMatches(a.host, domain) || domain.size() < xserver::fetch_policy::registrableDomain(a.host).size()) return;
    }
    if ((name.starts_with("__Secure-") || name.starts_with("__Host-")) && !(secure && a.https)) return;
    if (name.starts_with("__Host-") && (!domain.empty() || path != "/")) return;
    const std::string host = domain.empty() ? a.host : domain;
    for (const JarCookie& c : jarCookies())
        if (c.http_only && c.name == name && c.domain == host && c.path == path) return;   // the server's alone
    const std::string line = (domain.empty() ? a.host + "\tFALSE\t" : "." + domain + "\tTRUE\t") + path + "\t" + (secure ? "TRUE" : "FALSE") +
                             "\t" + std::to_string(expires) + "\t" + name + "\t" + value;
    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIELIST, line.c_str());
    g_cookies_dirty = true;
}

constexpr int kMaxRedirects = 8;

// What a redirect makes of a request, as browsers do it: a 303, and a 301 or 302 after
// a POST, become a GET without the body (or what said what the body was).
void redirected(Job& job, long code) {
    const bool to_get = code == 303 || ((code == 301 || code == 302) && (job.post || job.method == "POST"));
    if (!to_get) return;
    if (job.post) {
        job.post = false;
        job.content_type.clear();
        job.body.clear();
    }
    if (job.script && job.method != "HEAD" && job.method != "GET") {
        job.method = "GET";
        job.body.clear();
        std::erase_if(job.headers, [](const std::string& h) {
            std::string name = h.substr(0, h.find(':'));
            for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return name == "content-type" || name == "content-length" || name == "content-encoding" || name == "content-language";
        });
    }
}

// The network thread: takes queued requests, answers policy refusals and cache
// hits at once, and runs everything else concurrently in one multi handle.
// ── WebSockets ──────────────────────────────────────────────────────────────────
// A page's (kFetchWebSocket): each on a thread of its own, which does the handshake (as
// a page's fetch would connect: public addresses only, the certificate checked, the site's
// cookies if the compositor said so) and then carries messages between the server and the
// browser's stream (shared/web_socket_stream.h). curl answers the server's pings.
std::atomic<int> g_web_sockets{0};

struct WebSocketHandshake {
    std::string protocol, extensions;
};

size_t onWebSocketHeader(char* p, size_t sz, size_t n, void* ud) {
    auto* h = static_cast<WebSocketHandshake*>(ud);
    std::string_view line(p, sz * n);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return sz * n;
    const std::string name = lowerAscii(std::string(line.substr(0, colon)));
    const std::string value = trimmed(line.substr(colon + 1));
    if (name == "sec-websocket-protocol") h->protocol = value;
    else if (name == "sec-websocket-extensions") h->extensions = value;
    return sz * n;
}

// A whole frame sent, waiting for the socket as need be (up to 30 s in all).
bool webSocketSend(CURL* c, curl_socket_t sock, unsigned flags, std::string_view data) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    size_t off = 0;
    do {
        size_t sent = 0;
        const CURLcode rc = curl_ws_send(c, data.data() + off, data.size() - off, &sent, 0, flags);
        off += sent;
        if (rc == CURLE_AGAIN) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            pollfd p{sock, POLLOUT, 0};
            if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0) return false;
            continue;
        }
        if (rc != CURLE_OK) return false;
    } while (off < data.size());
    return true;
}

void webSocketSession(xserver::UniqueFd stream, uint32_t language) {
    namespace ws = shared::web_socket;
    const int out = stream.get();
    // The compositor's request, first on the stream (it wrote it before handing the other end on).
    ws::Reader from_browser(ws::kMaxMessage);
    std::optional<ws::Reader::Message> asked;
    {
        ws::Reader first(ws::kMaxRequest);
        timeval wait{5, 0};
        (void)::setsockopt(out, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
        asked = ws::readMessage(out, first);
        wait = {0, 0};
        (void)::setsockopt(out, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
        if (!asked || asked->kind != 'R') return;
        // Whatever the browser sent after it is its own.
        while (auto more = first.next()) from_browser.feed(ws::frame(more->kind, more->payload));
    }
    std::vector<std::string> lines;
    for (size_t at = 0; at < asked->payload.size() && lines.size() < 4;) {
        const size_t eol = asked->payload.find('\n', at);
        if (eol == std::string::npos) break;
        lines.push_back(asked->payload.substr(at, eol - at));
        at = eol + 1;
    }
    if (lines.size() != 4) return;
    const std::string& url = lines[0];
    const std::string& origin = lines[1];
    const std::string& protocols = lines[2];
    const bool cookies = lines[3] == "1";
    const auto failed = [&](const std::string& why) {
        LOG_INFO("WebSocket {}: {}", xserver::toldUrl(url, true), why);
        (void)ws::writeAll(out, ws::frame('E', why));
    };
    // (The compositor checked these; checked again, as everything it hands over is.)
    const std::string http_url = xserver::fetch_policy::webSocketHttpUrl(url);
    if (http_url.empty() || !xserver::fetch_policy::webUrlAllowed(http_url) || !xserver::fetch_policy::webSocketOriginAllowed(origin) ||
        !xserver::fetch_policy::webSocketProtocolsAllowed(protocols)) {
        failed("not an address a page may reach");
        return;
    }
    if (g_web_sockets.fetch_add(1) >= static_cast<int>(xserver::fetch_policy::kMaxWebSockets)) {
        g_web_sockets.fetch_sub(1);
        failed("too many WebSockets open");
        return;
    }
    struct Counted {
        ~Counted() { g_web_sockets.fetch_sub(1); }
    } counted;

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    CURL* c = handle.get();
    if (!c) {
        failed("out of memory");
        return;
    }
    WebSocketHandshake said;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Origin: " + origin).c_str());
    if (!protocols.empty()) headers = curl_slist_append(headers, ("Sec-WebSocket-Protocol: " + protocols).c_str());
    headers = curl_slist_append(headers, shared::webLanguageAt(language).header);
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> header_list(headers, curl_slist_free_all);
    curl_easy_setopt(c, CURLOPT_URL, shared::idn::urlToAscii(url).c_str());   // (한국.kr → xn--3e0b707e.kr: our own, not libidn2)
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "ws,wss");
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 2L);   // the handshake, then frames by curl_ws_send/recv
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, onSslContext);
    curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, openPublicSocket);
    curl_easy_setopt(c, CURLOPT_USERAGENT, shared::kWebUserAgent);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, kTimeoutSec);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);   // the handshake's, all of it
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onWebSocketHeader);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &said);
    if (cookies && g_multi.load() && g_cookies) {   // (the jar is the network thread's to open first)
        curl_easy_setopt(c, CURLOPT_SHARE, g_cookies);
        curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
    }
    const CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (rc != CURLE_OK || code != 101) {
        failed(rc != CURLE_OK ? curl_easy_strerror(rc) : "the server answered HTTP " + std::to_string(code));
        return;
    }
    // A protocol the page didn't offer, or none when it asked for one: not the page's
    // connection (as a browser has it).
    bool offered = said.protocol.empty() == protocols.empty();
    if (offered && !said.protocol.empty()) {
        offered = false;
        for (size_t at = 0; at <= protocols.size();) {
            const size_t end = std::min(protocols.find(',', at), protocols.size());
            if (protocols.compare(at, end - at, said.protocol) == 0 && end - at == said.protocol.size()) offered = true;
            at = end + 1;
        }
    }
    if (!offered) {
        failed("the server chose a protocol the page didn't offer (" + said.protocol + ")");
        return;
    }
    curl_socket_t sock = CURL_SOCKET_BAD;
    curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &sock);
    if (sock == CURL_SOCKET_BAD || !ws::writeAll(out, ws::frame('O', said.protocol + "\n" + said.extensions))) return;
    if (g_trace) LOG_INFO("WebSocket open: {}", url.substr(0, 200));

    // The end: the browser told, once.
    const auto closed = [&](bool clean, uint16_t code_, std::string_view reason) {
        (void)ws::writeAll(out, ws::frame('C', std::string(1, clean ? '\1' : '\0') + ws::closePayload(code_, reason)));
    };
    std::string message;           // one coming in, in pieces
    char kind = 0;
    std::string close_frame;       // the server's close, as it comes
    bool closing = false;          // the page closed it: the server's answer awaited
    std::chrono::steady_clock::time_point closing_until;
    bool drain = true;             // what came with the handshake, first
    while (true) {
        if (drain) {
            drain = false;
            while (true) {
                char buf[65536];
                size_t got = 0;
                const curl_ws_frame* meta = nullptr;
                const CURLcode r = curl_ws_recv(c, buf, sizeof(buf), &got, &meta);
                if (r == CURLE_AGAIN) break;
                if (r != CURLE_OK || !meta) {
                    closed(false, 1006, {});
                    return;
                }
                if (meta->flags & CURLWS_CLOSE) {
                    close_frame.append(buf, got);
                    if (meta->bytesleft > 0) continue;
                    if (!closing) (void)webSocketSend(c, sock, CURLWS_CLOSE, close_frame.substr(0, 2));   // its close answered
                    const uint16_t said_code = ws::closeCode(close_frame);
                    closed(true, said_code ? said_code : 1005, close_frame.size() > 2 ? std::string_view(close_frame).substr(2) : std::string_view{});
                    return;
                }
                if (!(meta->flags & (CURLWS_TEXT | CURLWS_BINARY))) continue;   // a ping or pong
                kind = (meta->flags & CURLWS_TEXT) ? 'T' : 'B';
                if (message.size() + got > ws::kMaxMessage) {
                    (void)webSocketSend(c, sock, CURLWS_CLOSE, ws::closePayload(1009, {}));
                    closed(false, 1009, {});
                    return;
                }
                message.append(buf, got);
                if (meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT)) {
                    if (!closing && !ws::writeAll(out, ws::frame(kind, message))) {   // the browser's gone
                        (void)webSocketSend(c, sock, CURLWS_CLOSE, ws::closePayload(1001, {}));
                        return;
                    }
                    message.clear();
                }
            }
        }
        // The browser's messages for the server.
        while (auto m = from_browser.next()) {
            if (closing) continue;
            if (m->kind == 'T' || m->kind == 'B') {
                if (!webSocketSend(c, sock, m->kind == 'T' ? CURLWS_TEXT : CURLWS_BINARY, m->payload)) {
                    closed(false, 1006, {});
                    return;
                }
            } else if (m->kind == 'C') {
                const uint16_t asked_code = ws::closeCode(m->payload);
                (void)webSocketSend(c, sock, CURLWS_CLOSE, asked_code ? ws::closePayload(asked_code, std::string_view(m->payload).substr(2)) : std::string{});
                closing = true;
                closing_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            }
        }
        if (from_browser.bad()) {
            (void)webSocketSend(c, sock, CURLWS_CLOSE, ws::closePayload(1009, {}));
            closed(false, 1006, {});
            return;
        }
        int wait = -1;
        if (closing) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(closing_until - std::chrono::steady_clock::now()).count();
            if (left <= 0) {   // no answer: closed all the same
                closed(false, 1006, {});
                return;
            }
            wait = static_cast<int>(left);
        }
        pollfd p[2] = {{sock, POLLIN, 0}, {out, POLLIN, 0}};
        const int n = ::poll(p, 2, wait);
        if (n < 0 && errno != EINTR) return;
        if (p[0].revents) drain = true;
        if (p[1].revents) {
            char buf[65536];
            const ssize_t got = ::read(out, buf, sizeof(buf));
            if (got <= 0 && !(got < 0 && errno == EINTR)) {   // the page or the browser went
                (void)webSocketSend(c, sock, CURLWS_CLOSE, ws::closePayload(1001, {}));
                return;
            }
            if (got > 0) from_browser.feed(std::string_view(buf, static_cast<size_t>(got)));
        }
    }
}

void networkLoop() {
    openCookies();
    CURLM* multi = curl_multi_init();
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 2L);   // be a polite tile client
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, 6L);
    g_multi = multi;
    std::chrono::steady_clock::time_point kept_cleared{};
    while (true) {
        std::deque<Job> jobs;
        {
            std::lock_guard<std::mutex> lk(g_jobs_mu);
            jobs.swap(g_jobs);
        }
        for (Job& job : jobs) {
            const auto now = std::chrono::steady_clock::now();
            shared::FetchReply r{};
            bool cacheable = false;
            size_t limit = 0;
            std::string body;
            std::optional<xfetch::KeptFile> kept;
            if (job.web) {
                limit = xserver::fetch_policy::kWebMaxBytes;   // the compositor checked who's asking
            }
            xserver::fetch_policy::Url app_url;
            if (job.app_host) limit = xserver::fetch_policy::kAppMaxBytes;
            if (job.clear_cookies) {
                // Here, on the thread whose transfers share the jar; its file emptied too
                // (a flush with none left may leave the old one).
                if (g_cookie_jar) {
                    curl_easy_setopt(g_cookie_jar, CURLOPT_COOKIELIST, "ALL");
                    std::error_code ec;
                    if (fs::exists(g_cookie_file, ec)) fs::resize_file(g_cookie_file, 0, ec);
                    g_cookies_dirty = false;
                    LOG_INFO("cookies cleared");
                }
                // What sites' scripts keep signs people in just as cookies do: it goes too.
                bool storage = g_site_storage.clear();
                {
                    std::lock_guard<std::mutex> lk(g_site_databases_mu);
                    storage = g_site_databases.clear() && storage;
                }
                LOG_INFO("sites' storage {}", storage ? "cleared" : "not all cleared");
                r.status_ = static_cast<int32_t>(g_cookie_jar && storage ? shared::FetchStatus::Ok : shared::FetchStatus::Unavailable);
                r.http_status_ = 200;
                body = "\ntext/plain\n";
                finish(job, r, body, now);
            } else if (job.clear_kept) {
                const bool all = g_kept.clear();
                kept_cleared = now;   // (what's on its way isn't kept after)
                LOG_INFO("kept files {}", all ? "cleared" : "not all cleared");
                r.status_ = static_cast<int32_t>(all ? shared::FetchStatus::Ok : shared::FetchStatus::Unavailable);
                r.http_status_ = 200;
                body = "\ntext/plain\n";
                finish(job, r, body, now);
            } else if (job.doc_storage) {
                const bool write = job.body.starts_with('W');
                std::optional<std::string> all;
                if (write ? g_site_storage.apply(job.url, std::string_view(job.body).substr(1)) : (all = g_site_storage.read(job.url)).has_value()) {
                    body = job.url + "\ntext/plain\n" + all.value_or(std::string{});
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                    r.http_status_ = 200;
                } else {
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Unavailable);
                }
                finish(job, r, body, now);
            } else if (job.doc_cookie) {
                // Here, on the thread whose transfers share the jar.
                if (!g_cookie_jar) {
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Unavailable);
                } else {
                    if (job.body.starts_with('W')) writeDocCookie(job.url, std::string_view(job.body).substr(1));
                    body = job.url + "\ntext/plain\n" + (job.body.starts_with('R') ? readDocCookie(job.url) : std::string{});
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                    r.http_status_ = 200;
                }
                finish(job, r, body, now);
            } else if (job.app_host ? !(xserver::fetch_policy::parse(job.url, app_url) && app_url.https)
                                    : !job.web && !xserver::fetch_policy::knownHost(job.url, &cacheable, &limit)) {
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Denied);
                finish(job, r, body, now);
            } else if (cacheable && readCache(job.url, body)) {
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                r.http_status_ = 200;
                r.from_cache_ = 1;
                finish(job, r, body, now);
            } else if (!job.keep_for.empty() && (kept = g_kept.find(keptKey(job))) && kept->fresh_until > std::time(nullptr)) {
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                r.http_status_ = 200;
                r.from_cache_ = 1;
                finish(job, r, kept->payload, now);
            } else if (CURL* c = curl_easy_init()) {
                auto* t = new Transfer{std::move(job), std::move(kept), {{}, limit}, cacheable, now};
                t->curl = c;
                setOptions(c, t->job.url, &t->body);
                if (t->job.web) setWebOptions(c);
                // (Photos sent over a slow line take their time: at 64 KB a second at least.)
                if (t->job.web && !t->job.body.empty()) curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L + static_cast<long>(t->job.body.size() >> 16));
                if (t->job.web && t->job.download) {
                    // Into its file, however big and however long it takes while it comes.
                    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onDownloadData);
                    curl_easy_setopt(c, CURLOPT_WRITEDATA, t);
                    curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(0));
                    curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
                    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, nullptr);   // the file as it is
                    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
                    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onDownloadProgress);
                    curl_easy_setopt(c, CURLOPT_XFERINFODATA, t);
                } else if (t->job.web && t->job.navigate && !t->job.script) {
                    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onPageHeader);
                    curl_easy_setopt(c, CURLOPT_HEADERDATA, t);
                } else if (t->job.web && t->job.script && t->job.stream) {
                    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onStreamData);
                    curl_easy_setopt(c, CURLOPT_WRITEDATA, t);
                }
                if (t->job.app_host) curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, openPublicSocket);
                if (!t->job.cookie_site.empty()) curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
                if (t->job.web && t->job.cookies && g_cookies) {
                    curl_easy_setopt(c, CURLOPT_SHARE, g_cookies);
                    curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");   // the engine on, the jar shared
                }
                if (t->job.web && t->job.script) {
                    // The method, the page's headers, a body if there's one.
                    if (t->job.method == "HEAD") curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
                    else if (t->job.method != "GET") curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, t->job.method.c_str());
                    if (!t->job.body.empty() || t->job.method == "POST" || t->job.method == "PUT" || t->job.method == "PATCH") {
                        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(t->job.body.size()));
                        curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, t->job.body.c_str());
                        if (t->job.method != "POST") curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, t->job.method.c_str());
                    }
                    for (const std::string& h : t->job.headers) t->headers = curl_slist_append(t->headers, h.c_str());
                    // curl's own defaults a page didn't ask for go (an empty value removes one).
                    t->headers = curl_slist_append(t->headers, "Expect:");
                    curl_easy_setopt(c, CURLOPT_HTTPHEADER, t->headers);
                    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
                    curl_easy_setopt(c, CURLOPT_HEADERDATA, &t->response_headers);
                } else if (t->job.web && t->job.post) {
                    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(t->job.body.size()));
                    curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, t->job.body.c_str());
                    t->headers = curl_slist_append(nullptr, ("Content-Type: " + t->job.content_type).c_str());
                    curl_easy_setopt(c, CURLOPT_HTTPHEADER, t->headers);
                }
                // (A page's script may ask for another one.)
                if (t->job.web && std::none_of(t->job.headers.begin(), t->job.headers.end(), [](const std::string& h) {
                        return ::strncasecmp(h.c_str(), "accept-language:", 16) == 0; })) {
                    t->headers = curl_slist_append(t->headers, shared::webLanguageAt(t->job.language).header);
                    curl_easy_setopt(c, CURLOPT_HTTPHEADER, t->headers);
                }
                if (t->kept) {
                    // Is it still good? (Neither, and it wouldn't have been kept past its time.)
                    if (!t->kept->etag.empty()) t->headers = curl_slist_append(t->headers, ("If-None-Match: " + t->kept->etag).c_str());
                    if (!t->kept->last_modified.empty()) t->headers = curl_slist_append(t->headers, ("If-Modified-Since: " + t->kept->last_modified).c_str());
                    curl_easy_setopt(c, CURLOPT_HTTPHEADER, t->headers);
                }
                curl_easy_setopt(c, CURLOPT_PRIVATE, t);
                curl_multi_add_handle(multi, c);
            } else {
                r.status_ = static_cast<int32_t>(shared::FetchStatus::NetworkError);
                finish(job, r, body, now);
            }
        }

        int running = 0;
        curl_multi_perform(multi, &running);
        int left = 0;
        while (CURLMsg* msg = curl_multi_info_read(multi, &left)) {
            if (msg->msg != CURLMSG_DONE) continue;
            CURL* c = msg->easy_handle;
            Transfer* t = nullptr;
            curl_easy_getinfo(c, CURLINFO_PRIVATE, &t);
            if (g_trace) {
                // Where its time went: waiting for one of the connections the limits
                // allow (from when it was handed to curl to when curl started it: what
                // curl's own total doesn't count; CURLINFO_QUEUE_TIME_T gave more than
                // the whole request), connecting, then the server.
                curl_off_t connect = 0, first = 0, total = 0;
                curl_easy_getinfo(c, CURLINFO_CONNECT_TIME_T, &connect);
                curl_easy_getinfo(c, CURLINFO_STARTTRANSFER_TIME_T, &first);
                curl_easy_getinfo(c, CURLINFO_TOTAL_TIME_T, &total);
                const long long handed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - t->started).count();
                const long long queue = std::max(0LL, handed - static_cast<long long>(total / 1000));
                LOG_INFO("trace {} curl: queued {} ms, connected {} ms, first byte {} ms, total {} ms", t->job.url,
                         queue, connect / 1000, first / 1000, total / 1000);
            }
            long code = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
            const CURLcode rc = msg->data.result;
            shared::FetchReply r{};
            r.http_status_ = static_cast<uint32_t>(code);
            long hops = t->job.hops;
            if (long followed = 0; curl_easy_getinfo(c, CURLINFO_REDIRECT_COUNT, &followed) == CURLE_OK) hops += followed;
            if (t->stream) {
                // Its head and what's come have gone already: how it ended goes after them.
                Stream& s = *t->stream;
                s.pending += shared::fetch_stream::frame(rc == CURLE_OK ? 'E' : 'F', rc == CURLE_OK ? "" : curl_easy_strerror(rc));
                s.ended = true;
                s.paused = nullptr;
                flushStream(s);
                if (rc != CURLE_OK && !s.broken)
                    LOG_INFO("{} → stopped after {} bytes: {}", xserver::toldUrl(t->job.url, true), t->written, curl_easy_strerror(rc));
                if (g_trace)
                    LOG_INFO("trace {} streamed {} bytes, took {} ms", t->job.url, t->written,
                             std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t->started).count());
                curl_multi_remove_handle(multi, c);
                if (t->job.cookies) g_cookies_dirty = true;
                curl_easy_cleanup(c);
                if (t->headers) curl_slist_free_all(t->headers);
                delete t;
                continue;
            }
            if (rc == CURLE_OK && code == 304 && t->kept) {
                if (hops == 0) {
                    // Still good, its server says, and for how long now.
                    xfetch::Said said = saidBy(c);
                    if (said.etag.empty()) said.etag = t->kept->etag;
                    if (said.last_modified.empty()) said.last_modified = t->kept->last_modified;
                    // (One that brings a cookie: still good, but asked about each time.)
                    const bool cookie = std::exchange(said.set_cookie, false);
                    if (const auto v = xfetch::judge(said, std::time(nullptr)); !v.keep) g_kept.drop(keptKey(t->job));
                    else g_kept.freshen(keptKey(t->job), cookie ? 0 : v.fresh_until);
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                    r.http_status_ = 200;
                    r.from_cache_ = 1;
                    finish(t->job, r, t->kept->payload, t->started);
                } else {
                    // Another address's answer, about its own file: asked for afresh.
                    Job again = std::move(t->job);
                    again.keep_for.clear();
                    std::lock_guard<std::mutex> lk(g_jobs_mu);
                    g_jobs.push_front(std::move(again));
                }
                if (t->job.cookies) g_cookies_dirty = true;
                curl_multi_remove_handle(multi, c);
                curl_easy_cleanup(c);
                if (t->headers) curl_slist_free_all(t->headers);
                delete t;
                continue;
            }
            if (rc == CURLE_OK && !t->job.cookie_site.empty() && (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)) {
                char* location = nullptr;
                curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &location);
                if (location && xserver::fetch_policy::webUrlAllowed(location)) {
                    if (t->job.cookies) g_cookies_dirty = true;   // a step's Set-Cookie
                    if (t->job.hops >= kMaxRedirects) {
                        r.status_ = static_cast<int32_t>(shared::FetchStatus::NetworkError);
                        finish(t->job, r, {}, t->started, "too many redirects");
                    } else {
                        Job next = std::move(t->job);
                        next.url = location;
                        next.keep_for.clear();   // (kept under the address asked for, or not at all)
                        ++next.hops;
                        next.cookies = xserver::fetch_policy::webSite(next.url) == next.cookie_site;
                        redirected(next, code);
                        std::lock_guard<std::mutex> lk(g_jobs_mu);
                        g_jobs.push_front(std::move(next));
                    }
                    curl_multi_remove_handle(multi, c);
                    curl_easy_cleanup(c);
                    if (t->headers) curl_slist_free_all(t->headers);
                    delete t;
                    continue;
                }
            }
            if (t->is_file) {
                // A file to keep: what it is, for the Browser to ask for it as a download.
                char* final_url = nullptr;
                curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &final_url);
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Download);
                std::string about = std::string(final_url ? final_url : t->job.url.c_str()) + "\n" + t->type + "\n" + t->length + "\n" +
                                    dispositionName(t->disposition) + "\n" + (isAttachment(t->disposition) ? "attachment\n" : "\n");
                std::erase_if(about, [](char ch) { return ch == '\r'; });
                finish(t->job, r, about, t->started);
                curl_multi_remove_handle(multi, c);
                curl_easy_cleanup(c);
                if (t->headers) curl_slist_free_all(t->headers);
                delete t;
                continue;
            }
            if (t->job.download) {
                // All of it written (an error status's body isn't: it's a failure).
                if (rc == CURLE_OK && code >= 200 && code < 300) {
                    r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
                    r.size_ = t->written;
                } else {
                    r.status_ = static_cast<int32_t>(rc == CURLE_OK ? shared::FetchStatus::HttpError : shared::FetchStatus::NetworkError);
                    if (t->write_failed) r.status_ = static_cast<int32_t>(shared::FetchStatus::TooLarge);
                }
                if (rc != CURLE_OK) LOG_INFO("download {} → curl {} after {} bytes", xserver::toldUrl(t->job.url, true), static_cast<int>(rc), t->written);
                finish(t->job, r, {}, t->started);
                curl_multi_remove_handle(multi, c);
                if (t->job.cookies) g_cookies_dirty = true;
                curl_easy_cleanup(c);
                if (t->headers) curl_slist_free_all(t->headers);
                delete t;
                continue;
            }
            if (rc == CURLE_WRITE_ERROR || rc == CURLE_FILESIZE_EXCEEDED)
                r.status_ = static_cast<int32_t>(shared::FetchStatus::TooLarge);
            else if (rc != CURLE_OK)
                r.status_ = static_cast<int32_t>(shared::FetchStatus::NetworkError);
            else if (t->job.web)
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);   // a 404 page is still a page
            else if (code < 200 || code >= 300)
                r.status_ = static_cast<int32_t>(shared::FetchStatus::HttpError);
            else
                r.status_ = static_cast<int32_t>(shared::FetchStatus::Ok);
            if (t->job.web && r.status_ == static_cast<int32_t>(shared::FetchStatus::Ok)) {
                // Where it ended up, and what it says it is: relative links need the one,
                // and deciding how to show it the other.
                char* final_url = nullptr;
                char* content_type = nullptr;
                curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &final_url);
                curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &content_type);
                std::string head = std::string(final_url ? final_url : t->job.url.c_str()) + "\n" + (content_type ? content_type : "") + "\n";
                if (t->job.script) head += std::to_string(t->response_headers.size()) + "\n" + t->response_headers;
                t->body.data.insert(0, head);
            }
            if (r.status_ == static_cast<int32_t>(shared::FetchStatus::Ok) && t->cacheable &&
                t->body.data.size() <= kMaxCached)
                writeCache(t->job.url, t->body.data);
            finish(t->job, r, t->body.data, t->started, rc == CURLE_OK ? nullptr : curl_easy_strerror(rc));
            if (!t->job.keep_for.empty() && r.status_ == static_cast<int32_t>(shared::FetchStatus::Ok) && code == 200 && hops == 0) {
                const xfetch::Said said = saidBy(c);
                if (const auto v = xfetch::judge(said, std::time(nullptr)); v.keep && t->started > kept_cleared)
                    g_kept.keep(keptKey(t->job), {std::move(t->body.data), said.etag, said.last_modified, v.fresh_until});
                else if (t->kept)
                    g_kept.drop(keptKey(t->job));   // (it was, and may not be now)
            }
            curl_multi_remove_handle(multi, c);
            if (t->job.cookies) g_cookies_dirty = true;
            curl_easy_cleanup(c);
            if (t->headers) curl_slist_free_all(t->headers);
            delete t;
        }
        // Sleep until a socket is ready, a timer is due, or main() queues a
        // request (curl_multi_wakeup).
        writeCookies();
        g_site_storage.save();
        // Streamed answers: what their readers have room for now, and woken when there's more.
        std::vector<curl_waitfd> waits;
        for (auto it = g_streams.begin(); it != g_streams.end();) {
            Stream& s = **it;
            flushStream(s);
            if (s.paused && (s.broken || s.held() < kStreamResume)) curl_easy_pause(std::exchange(s.paused, nullptr), CURLPAUSE_CONT);
            if (s.broken || (s.ended && s.held() == 0)) {
                it = g_streams.erase(it);
                continue;
            }
            if (s.held() != 0) waits.push_back({s.fd.get(), CURL_WAIT_POLLOUT, 0});
            ++it;
        }
        curl_multi_poll(multi, waits.empty() ? nullptr : waits.data(), static_cast<unsigned>(waits.size()), 1000, nullptr);
    }
}

}  // namespace

int main() {
    shared::Logger::init("xfetch");
    xserver::installCrashHandler("xfetch");
    std::signal(SIGPIPE, SIG_IGN);
    // Not through a proxy: one is mostly in the home network, where nothing may be asked
    // (openPublicSocket), and one that was used would reach that network for a page.
    for (const char* n : {"http_proxy", "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"}) ::unsetenv(n);
    curl_global_init(CURL_GLOBAL_DEFAULT);

    if (const char* home = std::getenv("HOME"); home && *home) {
        std::error_code ec;
        fs::path dir = fs::path(home) / ".cache" / "freebsdx" / "fetch";
        fs::create_directories(dir, ec);
        if (!ec) g_cache_dir = dir;
        if (!g_kept.open(fs::path(home) / ".cache" / "freebsdx" / "web")) LOG_WARN("no folder for the pages' files: none is kept");
        fbx::shared::appdata::moveOld(fbx::shared::appdata::kDesktop);   // (cookies.txt was one up)
        g_cookie_file = fbx::shared::appdata::desktop("cookies.txt");
        if (!g_site_storage.open(fbx::shared::appdata::desktop("site-storage"))) LOG_WARN("no folder for what sites keep: it's gone when the page is");
        if (!g_site_databases.open(fbx::shared::appdata::desktop("site-databases"))) LOG_WARN("no folder for sites' databases");
    }

    const char* path = std::getenv("XBUS_SOCKET");
    g_sock = std::make_shared<xserver::IpcSocket>(std::string(path && *path ? path : "/tmp/freebsdx.sock"));
    bool connected = false;
    for (int i = 0; i < 50 && !(connected = g_sock->connect()); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!connected) { LOG_ERROR("can't reach the compositor"); return 1; }

    shared::XBusMessage reg{};
    reg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(reg.service_name_, "com.freebsdx.Fetch", sizeof(reg.service_name_) - 1);
    reg.opcode_ = static_cast<uint32_t>(shared::FetchOpcode::ProviderRegister);
    {
        std::lock_guard<std::mutex> lk(g_send_mu);
        (void)g_sock->sendMessage({reinterpret_cast<const uint8_t*>(&reg), sizeof(reg)});
    }
    fbx::aside(networkLoop);
    fbx::aside(databaseThread);
    LOG_INFO("serving com.freebsdx.Fetch (cache: {})", g_cache_dir.empty() ? "none" : g_cache_dir.string());

    // Every connection also gets the compositor's broadcasts; only relayed Gets matter.
    // The compositor caps relayed requests (kMaxPending), which bounds this queue.
    while (true) {
        auto res = g_sock->receiveMessage();
        if (!res) break;   // the compositor went away: so do we
        const auto& data = res->first;
        if (data.size() < sizeof(shared::XBusMessage)) continue;
        shared::XBusMessage m{};
        std::memcpy(&m, data.data(), sizeof(m));
        if (m.magic_ != shared::XBUS_MAGIC || std::strcmp(m.service_name_, "com.freebsdx.Fetch") != 0 ||
            m.opcode_ != static_cast<uint32_t>(shared::FetchOpcode::Get))
            continue;
        shared::FetchRequest req{};
        std::memcpy(&req, m.payload_, sizeof(req));
        req.url_[sizeof(req.url_) - 1] = '\0';
        std::string url(req.url_);
        if ((req.flags_ & shared::kFetchWebSocket) && (req.flags_ & shared::kFetchWeb)) {
            if (res->second.isValid()) fbx::aside(webSocketSession, std::move(res->second), (req.flags_ & shared::kFetchLanguageMask) >> shared::kFetchLanguageShift);
            continue;
        }
        Job job{m.transaction_id_, {}, (req.flags_ & shared::kFetchWeb) != 0, std::chrono::steady_clock::now()};
        job.cookies = job.web && (req.flags_ & shared::kFetchCookies);
        job.language = (req.flags_ & shared::kFetchLanguageMask) >> shared::kFetchLanguageShift;
        job.app_host = !job.web && (req.flags_ & shared::kFetchAppHost);
        job.clear_cookies = job.web && (req.flags_ & shared::kFetchClearCookies);
        job.clear_kept = job.web && (req.flags_ & shared::kFetchClearKept);
        if (job.web && (req.flags_ & shared::kFetchKeep)) job.keep_for = req.url_;   // (the site; the address is in the descriptor)
        job.navigate = job.web && (req.flags_ & shared::kFetchNavigate) && !(req.flags_ & (shared::kFetchPost | shared::kFetchScript));
        if ((req.flags_ & shared::kFetchDownload) && job.web) {
            // The file to write it to, holding "<url>\n" (the compositor's checked copy):
            // read, then emptied for the file's own bytes.
            if (!res->second.isValid()) continue;
            std::string head(xserver::fetch_policy::kWebMaxUrl + 1, '\0');
            const ssize_t got = ::pread(res->second.get(), head.data(), head.size(), 0);
            const size_t eol = got > 0 ? head.find('\n') : std::string::npos;
            if (eol == std::string::npos || eol >= static_cast<size_t>(got) || ::ftruncate(res->second.get(), 0) != 0 ||
                ::lseek(res->second.get(), 0, SEEK_SET) != 0)
                continue;
            url = head.substr(0, eol);
            job.download = std::make_shared<xserver::UniqueFd>(std::move(res->second));
            job.navigate = false;
        } else if ((req.flags_ & (shared::kFetchDocCookie | shared::kFetchDocStorage)) && job.cookies) {
            // The compositor's own checked copy: "<page url>\nR", "<page url>\nW<cookie, or changes>" or "<page url>\nI<request>".
            const bool storage = (req.flags_ & shared::kFetchDocStorage) != 0;
            struct stat st{};
            const int fd = res->second.get();
            if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) > xserver::fetch_policy::kWebMaxUrl + (storage ? xserver::fetch_policy::kWebMaxDatabase : 8192))
                continue;
            std::string request(static_cast<size_t>(st.st_size), '\0');
            if (::pread(fd, request.data(), request.size(), 0) != st.st_size) continue;
            const size_t eol = request.find('\n');
            if (eol == std::string::npos || eol + 1 >= request.size()) continue;
            url = request.substr(0, eol);
            job.doc_database = storage && request[eol + 1] == 'I';
            (job.doc_database ? job.doc_database : storage ? job.doc_storage : job.doc_cookie) = true;
            job.body = request.substr(eol + (job.doc_database ? 2 : 1));
        } else if ((req.flags_ & shared::kFetchScript) && job.web) {
            // The compositor's own checked copy: "<method>\n<url>\n<headers>\n\n<body>".
            struct stat st{};
            const int fd = res->second.get();
            if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) > xserver::fetch_policy::kWebMaxScriptRequest)
                continue;
            std::string request(static_cast<size_t>(st.st_size), '\0');
            if (::pread(fd, request.data(), request.size(), 0) != st.st_size) continue;
            const size_t m_end = request.find('\n');
            const size_t u_end = m_end == std::string::npos ? std::string::npos : request.find('\n', m_end + 1);
            if (u_end == std::string::npos) continue;
            job.script = true;
            job.method = request.substr(0, m_end);
            url = request.substr(m_end + 1, u_end - m_end - 1);
            size_t at = u_end + 1;
            while (at < request.size()) {
                const size_t eol = request.find('\n', at);
                if (eol == std::string::npos) break;
                if (eol == at) { at = eol + 1; break; }
                job.headers.push_back(request.substr(at, eol - at));
                at = eol + 1;
            }
            job.body = request.substr(std::min(at, request.size()));
            const auto referer = [](const std::string& h) { return h.starts_with("Referer:"); };
            if (job.method != "GET" || !job.body.empty() || !std::ranges::all_of(job.headers, referer)) job.keep_for.clear();
            job.stream = (req.flags_ & shared::kFetchStream) && job.keep_for.empty();
        } else if ((req.flags_ & shared::kFetchPost) && job.web) {
            // The compositor's own copy, already checked: "<url>\n<content type>\n<body>".
            struct stat st{};
            const int fd = res->second.get();
            if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<size_t>(st.st_size) >= xserver::fetch_policy::kWebMaxPost)
                continue;
            std::string request(static_cast<size_t>(st.st_size), '\0');
            if (::pread(fd, request.data(), request.size(), 0) != st.st_size) continue;
            const size_t first = request.find('\n');
            const size_t second = first == std::string::npos ? std::string::npos : request.find('\n', first + 1);
            if (second == std::string::npos) continue;
            url = request.substr(0, first);
            job.post = true;
            job.content_type = request.substr(first + 1, second - first - 1);
            job.body = request.substr(second + 1);
        } else if (req.flags_ & shared::kFetchUrlInFd) {
            // The compositor's own copy of a long address, already checked.
            struct stat st{};
            const int url_fd = res->second.get();
            if (url_fd < 0 || ::fstat(url_fd, &st) != 0 || st.st_size <= 0 ||
                static_cast<size_t>(st.st_size) >= xserver::fetch_policy::kWebMaxUrl)
                continue;
            url.resize(static_cast<size_t>(st.st_size));
            if (::pread(url_fd, url.data(), url.size(), 0) != st.st_size) continue;
        }
        if (job.doc_database) {
            job.url = std::move(url);
            std::lock_guard<std::mutex> lk(g_database_jobs_mu);
            g_database_jobs.push_back(std::move(job));
            g_database_wake.notify_one();
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_jobs_mu);
            job.url = std::move(url);
            if (job.cookies) job.cookie_site = xserver::fetch_policy::webSite(job.url);
            g_jobs.push_back(std::move(job));
        }
        if (CURLM* multi = g_multi.load()) curl_multi_wakeup(multi);
    }
    LOG_INFO("compositor closed the connection; exiting");
    g_site_storage.save(true);
    std::_Exit(0);   // detached transfers may be mid-request: skip atexit teardown
}
