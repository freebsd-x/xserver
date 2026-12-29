#include "web_cache.h"

#include <curl/curl.h>
#include <fcntl.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace fbx::xfetch {

namespace {

constexpr time_t   kYear = 365 * 24 * 3600;
constexpr time_t   kGuessedMost = 24 * 3600;    // for one that doesn't say how long
constexpr uint64_t kMaxQueued = 64ull << 20;    // waiting to be written: more isn't kept
constexpr char     kMagic[] = "FBXWEB1 ";       // then 20 digits (fresh_until), written over in place
constexpr size_t   kMaxHead = 64 * 1024;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// A header's comma-separated items (a comma in quotes doesn't separate).
template <class F>
void eachItem(std::string_view list, F&& f) {
    size_t from = 0;
    bool quoted = false;
    for (size_t i = 0; i <= list.size(); ++i) {
        if (i < list.size() && list[i] == '"') quoted = !quoted;
        if (i < list.size() && (list[i] != ',' || quoted)) continue;
        if (const auto item = trim(list.substr(from, i - from)); !item.empty()) f(item);
        from = i + 1;
    }
}

// A number of seconds: nothing if it isn't one; more than a year is a year.
std::optional<time_t> seconds(std::string_view s) {
    s = trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    if (s.empty() || !std::ranges::all_of(s, [](unsigned char c) { return std::isdigit(c); })) return std::nullopt;
    long long v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec == std::errc::result_out_of_range) return kYear;
    return static_cast<time_t>(std::min<long long>(v, kYear));
}

bool plain(const std::string& s) {
    return std::ranges::none_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

bool readAll(int fd, char* to, size_t n, off_t at) {
    while (n > 0) {
        const ssize_t got = ::pread(fd, to, n, at);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        to += got;
        at += got;
        n -= static_cast<size_t>(got);
    }
    return true;
}

bool writeAll(int fd, const char* from, size_t n) {
    while (n > 0) {
        const ssize_t put = ::write(fd, from, n);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        from += put;
        n -= static_cast<size_t>(put);
    }
    return true;
}

std::string first(time_t until) {
    char line[40];
    std::snprintf(line, sizeof(line), "%s%020lld\n", kMagic, static_cast<long long>(std::max<time_t>(until, 0)));
    return line;
}

// Everything before the payload.
std::string headOf(const WebKey& key, const KeptFile& f) {
    return first(f.fresh_until) + key.kind + "\n" + key.site + "\n" + key.url + "\n" + f.etag + "\n" + f.last_modified + "\n" +
           std::to_string(f.payload.size()) + "\n";
}

}  // namespace

Verdict judge(const Said& said, time_t now) {
    const std::string type = lower(said.content_type.substr(0, said.content_type.find(';')));
    if (type.find("html") != std::string::npos) return {};   // a page (a frame's), not a file of one
    if (said.set_cookie) return {};
    bool no = false, ask = false;
    std::optional<time_t> max_age;
    eachItem(said.cache_control, [&](std::string_view item) {
        const size_t eq = item.find('=');
        const std::string name = lower(trim(item.substr(0, eq)));
        if (name == "no-store" || name == "private") no = true;
        else if (name == "no-cache") ask = true;
        else if (name == "max-age" && !max_age) max_age = eq == std::string_view::npos ? 0 : seconds(item.substr(eq + 1)).value_or(0);
    });
    if (said.cache_control.empty() && lower(said.pragma).find("no-cache") != std::string::npos) ask = true;
    // Every request for a file says the same but for these.
    eachItem(said.vary, [&](std::string_view item) {
        const std::string name = lower(item);
        if (name == "*" || name == "cookie" || name == "referer") no = true;
        else if (name == "accept-language") ask = true;   // (the desktop's, which may be another by then)
    });
    if (no) return {};

    const time_t dated = said.date.empty() ? -1 : curl_getdate(said.date.c_str(), nullptr);
    const time_t from = dated > 0 ? dated : now;
    time_t lasts = 0;
    if (max_age) {
        lasts = *max_age;
    } else if (!said.expires.empty()) {
        const time_t end = curl_getdate(said.expires.c_str(), nullptr);   // ("0", "-1": already past)
        lasts = end > from ? std::min(end - from, kYear) : 0;
    } else if (!said.last_modified.empty()) {
        // Doesn't say: a tenth of the time it's gone unchanged, as browsers have it.
        const time_t changed = curl_getdate(said.last_modified.c_str(), nullptr);
        if (changed > 0 && changed < from) lasts = std::min((from - changed) / 10, kGuessedMost);
    }
    lasts -= std::min(lasts, seconds(said.age).value_or(0));
    Verdict v;
    v.fresh_until = ask || lasts <= 0 ? 0 : now + lasts;
    v.keep = v.fresh_until > 0 || !said.etag.empty() || !said.last_modified.empty();
    return v;
}

WebCache::~WebCache() {
    std::unique_lock<std::mutex> lk(mu_);
    stop_ = true;
    cv_.notify_all();
    idle_.wait(lk, [&] { return !running_; });
}

bool WebCache::open(const fs::path& dir, uint64_t max_bytes, uint64_t leave_free) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || ::chmod(dir.c_str(), 0700) != 0) return false;
    dir_ = dir;
    max_bytes_ = max_bytes;
    leave_free_ = leave_free;
    running_ = true;
    try {
        std::thread([this] { writer(); }).detach();
    } catch (const std::system_error&) {
        running_ = false;
        dir_.clear();
        return false;
    }
    return true;
}

fs::path WebCache::pathOf(const WebKey& key) const {
    const std::string all = key.kind + "\n" + key.site + "\n" + key.url;
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(all.data()), all.size(), hash);
    std::string name;
    for (int i = 0; i < 20; ++i) {
        char two[3];
        std::snprintf(two, sizeof(two), "%02x", hash[i]);
        name += two;
    }
    return dir_ / name;
}

std::optional<KeptFile> WebCache::find(const WebKey& key) {
    if (dir_.empty()) return std::nullopt;
    const int fd = ::open(pathOf(key).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    struct Close {
        int fd;
        ~Close() { ::close(fd); }
    } close{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return std::nullopt;
    std::string head(std::min<size_t>(static_cast<size_t>(st.st_size), kMaxHead), '\0');
    if (!readAll(fd, head.data(), head.size(), 0) || !head.starts_with(kMagic)) return std::nullopt;
    std::string lines[7];
    size_t at = 0;
    for (std::string& line : lines) {
        const size_t eol = head.find('\n', at);
        if (eol == std::string::npos) return std::nullopt;
        line = head.substr(at, eol - at);
        at = eol + 1;
    }
    // (The names are hashes: is it this one? And all of it there?)
    if (lines[1] != key.kind || lines[2] != key.site || lines[3] != key.url) return std::nullopt;
    uint64_t size = 0;
    const std::string& digits = lines[6];
    const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), size);
    if (r.ec != std::errc{} || r.ptr != digits.data() + digits.size() || size != static_cast<uint64_t>(st.st_size) - at) return std::nullopt;
    KeptFile out;
    out.fresh_until = static_cast<time_t>(std::strtoll(lines[0].c_str() + sizeof(kMagic) - 1, nullptr, 10));
    out.etag = lines[4];
    out.last_modified = lines[5];
    out.payload.resize(size);
    const size_t have = std::min<size_t>(head.size() - at, size);
    std::memcpy(out.payload.data(), head.data() + at, have);
    if (!readAll(fd, out.payload.data() + have, size - have, static_cast<off_t>(at + have))) return std::nullopt;
    // Used now: the last to go when room is made.
    (void)::utimensat(AT_FDCWD, pathOf(key).c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
    return out;
}

void WebCache::keep(WebKey key, KeptFile file) {
    if (dir_.empty() || file.payload.size() > max_bytes_ / 4) return;
    if (!plain(key.url) || !plain(key.site) || !plain(key.kind) || !plain(file.etag) || !plain(file.last_modified)) return;
    if (key.url.size() + file.etag.size() + file.last_modified.size() > kMaxHead / 2) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (queued_bytes_ + file.payload.size() > kMaxQueued) return;
    queued_bytes_ += file.payload.size();
    queue_.push_back({std::move(key), std::move(file), 0, false});
    cv_.notify_one();
}

void WebCache::freshen(WebKey key, time_t until) {
    if (dir_.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.push_back({std::move(key), std::nullopt, until, false});
    cv_.notify_one();
}

void WebCache::drop(WebKey key) {
    if (dir_.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.push_back({std::move(key), std::nullopt, 0, true});
    cv_.notify_one();
}

void WebCache::settle() {
    std::unique_lock<std::mutex> lk(mu_);
    idle_.wait(lk, [&] { return !running_ || (queue_.empty() && !busy_); });
}

bool WebCache::clear() {
    if (dir_.empty()) return true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.clear();
        queued_bytes_ = 0;
        ++cleared_;
    }
    std::lock_guard<std::mutex> disk(disk_mu_);
    bool all = true;
    std::error_code ec;
    for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code gone;
        fs::remove(it->path(), gone);   // (files only: a folder with something in it stays)
        if (gone) all = false;
    }
    total_ = 0;
    return all && !ec;
}

void WebCache::writer() {
    {
        // What's there from before, and half-written ones from a crash gone.
        std::lock_guard<std::mutex> disk(disk_mu_);
        std::error_code ec;
        for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e;
            if (it->path().filename().native().ends_with(".part")) fs::remove(it->path(), e);
            else if (const auto n = fs::file_size(it->path(), e); !e) total_ += n;
        }
        if (total_ > max_bytes_) makeRoom();
    }
    std::unique_lock<std::mutex> lk(mu_);
    while (true) {
        if (queue_.empty()) idle_.notify_all();
        cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
        if (stop_) break;
        Work w = std::move(queue_.front());
        queue_.pop_front();
        if (w.file) queued_bytes_ -= w.file->payload.size();
        const uint64_t before = cleared_;
        busy_ = true;
        lk.unlock();
        {
            std::lock_guard<std::mutex> disk(disk_mu_);
            bool still;
            {
                std::lock_guard<std::mutex> again(mu_);
                still = cleared_ == before;   // (cleared as we came here: not written after all)
            }
            if (still) write(w);
        }
        w = {};
        lk.lock();
        busy_ = false;
    }
    running_ = false;
    idle_.notify_all();
}

void WebCache::write(const Work& w) {
    const fs::path p = pathOf(w.key);
    if (w.drop) {
        struct stat old{};
        if (::lstat(p.c_str(), &old) == 0 && ::unlink(p.c_str()) == 0) total_ -= std::min(total_, static_cast<uint64_t>(old.st_size));
        return;
    }
    if (!w.file) {
        const int fd = ::open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return;
        char magic[sizeof(kMagic) - 1];
        const std::string line = first(w.until);
        if (readAll(fd, magic, sizeof(magic), 0) && std::memcmp(magic, kMagic, sizeof(magic)) == 0)
            (void)::pwrite(fd, line.data(), line.size(), 0);
        ::close(fd);
        return;
    }
    struct statvfs disk{};
    if (::statvfs(dir_.c_str(), &disk) != 0 ||
        static_cast<uint64_t>(disk.f_bavail) * disk.f_frsize < leave_free_ + w.file->payload.size())
        return;
    struct stat old{};
    const uint64_t was = ::lstat(p.c_str(), &old) == 0 ? static_cast<uint64_t>(old.st_size) : 0;
    const std::string part = p.native() + ".part";
    const int fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    const std::string head = headOf(w.key, *w.file);
    const bool ok = writeAll(fd, head.data(), head.size()) && writeAll(fd, w.file->payload.data(), w.file->payload.size());
    if (::close(fd) != 0 || !ok || ::rename(part.c_str(), p.c_str()) != 0) {   // (whole, or not there)
        ::unlink(part.c_str());
        return;
    }
    total_ += head.size() + w.file->payload.size();
    total_ -= std::min(total_, was);
    if (total_ > max_bytes_) makeRoom();
}

// Down to nine tenths, the longest unused first.
void WebCache::makeRoom() {
    struct One {
        fs::path path;
        timespec used;
        uint64_t size;
    };
    std::vector<One> all;
    std::error_code ec;
    total_ = 0;
    for (fs::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        struct stat st{};
        if (::lstat(it->path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        all.push_back({it->path(), st.st_mtim, static_cast<uint64_t>(st.st_size)});
        total_ += static_cast<uint64_t>(st.st_size);
    }
    std::ranges::sort(all, [](const One& a, const One& b) {
        return a.used.tv_sec != b.used.tv_sec ? a.used.tv_sec < b.used.tv_sec : a.used.tv_nsec < b.used.tv_nsec;
    });
    for (const One& o : all) {
        if (total_ <= max_bytes_ / 10 * 9) break;
        if (::unlink(o.path.c_str()) == 0) total_ -= o.size;
    }
}

}  // namespace fbx::xfetch
