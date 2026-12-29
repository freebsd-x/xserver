#pragma once
// What sites' scripts keep with localStorage, between the browser's runs: a file for each
// address (scheme, host, port), in a folder only the user can read. The compositor has seen
// to it that a page asks for its own site only; which address it is, is worked out here.
#include "shared/site_storage.h"

#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace fbx::xfetch {

class SiteStorage {
public:
    static constexpr uint64_t kMaxBytes = 200ull << 20;   // every address's; the longest unused go first
    using Clock = std::chrono::steady_clock;

    // The file for a page's address: "https~www.example.com", "http~localhost~8000". Empty:
    // it has none (not on the web, or no name a host can have).
    [[nodiscard]] static std::string nameOf(std::string_view url) {
        const auto lower = [](std::string_view v) {
            std::string s(v);
            for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        };
        const size_t at = url.find("://");
        if (at == std::string_view::npos) return {};
        const std::string scheme = lower(url.substr(0, at));
        if (scheme != "http" && scheme != "https") return {};
        std::string_view rest = url.substr(at + 3);
        const std::string authority = lower(rest.substr(0, rest.find_first_of("/?#")));
        const size_t colon = authority.find(':');
        const std::string host = authority.substr(0, colon);
        std::string port = colon == std::string::npos ? "" : authority.substr(colon + 1);
        port.erase(0, std::min(port.find_first_not_of('0'), port.size()));
        if (port == (scheme == "http" ? "80" : "443")) port.clear();
        const auto plain = [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '-' || c == '_'; };
        if (host.empty() || host.size() > 230 || !std::ranges::all_of(host, plain) || port.size() > 5 ||
            !std::ranges::all_of(port, [](unsigned char c) { return std::isdigit(c) != 0; }))
            return {};
        return scheme + "~" + host + (port.empty() ? "" : "~" + port);
    }

    // False if there's no such folder and it can't be made: then nothing is kept.
    bool open(const std::filesystem::path& dir, uint64_t max_bytes = kMaxBytes) {
        std::lock_guard<std::mutex> lock(mu_);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        struct stat st{};
        if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || ::chmod(dir.c_str(), 0700) != 0) return false;
        dir_ = dir;
        max_bytes_ = max_bytes;
        return true;
    }

    // All a page there has kept, as changes that make it. Nothing: it can't keep any.
    [[nodiscard]] std::optional<std::string> read(std::string_view url) {
        std::lock_guard<std::mutex> lock(mu_);
        Site* s = siteOf(url);
        if (!s) return std::nullopt;
        return whole(*s);
    }

    // What a page there changed. False, and none of it done: not whole, or too much.
    bool apply(std::string_view url, std::string_view changes) {
        std::vector<shared::site_storage::Change> list;
        if (!shared::site_storage::decode(changes, list)) return false;
        std::lock_guard<std::mutex> lock(mu_);
        Site* s = siteOf(url);
        if (!s) return false;
        size_t more = 0;
        for (const auto& c : list) more += c.key.size() + c.value.size();
        if (s->units + more <= shared::site_storage::kMaxUnits && s->items.size() + list.size() <= shared::site_storage::kMaxItems) {
            (void)put(s->items, s->units, list);   // (there's room whatever they are)
        } else {
            auto items = s->items;
            size_t units = s->units;
            if (!put(items, units, list)) return false;
            s->items = std::move(items);
            s->units = units;
        }
        s->dirty = true;
        if (Clock::now() - s->written >= std::chrono::seconds(1)) write(nameOf(url), *s);   // (one that keeps changing: by save())
        return true;
    }

    // Writes what's waiting; from time to time, and (`all`) at the end.
    void save(bool all = false) {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& [name, s] : sites_)
            if (s.dirty && (all || Clock::now() - s.written >= std::chrono::seconds(1))) write(name, s);
        if (sites_.size() > 16) std::erase_if(sites_, [](const auto& e) { return !e.second.dirty; });
    }

    // Every address's gone. False if one couldn't be removed.
    bool clear() {
        std::lock_guard<std::mutex> lock(mu_);
        sites_.clear();
        if (dir_.empty()) return true;
        bool gone = true;
        for (const auto& f : files()) gone = ::unlink(std::get<2>(f).c_str()) == 0 && gone;
        return gone;
    }

private:
    using Items = std::map<std::u16string, std::u16string>;
    struct Site {
        Items             items;
        size_t            units = 0;
        bool              dirty = false;
        Clock::time_point written{};
    };

    static bool put(Items& items, size_t& units, const std::vector<shared::site_storage::Change>& list) {
        for (const auto& c : list) {
            if (c.op == 'C') {
                items.clear();
                units = 0;
                continue;
            }
            if (const auto it = items.find(c.key); it != items.end()) {
                units -= it->first.size() + it->second.size();
                items.erase(it);
            }
            if (c.op != 'S') continue;
            units += c.key.size() + c.value.size();
            items.emplace(c.key, c.value);
            if (units > shared::site_storage::kMaxUnits || items.size() > shared::site_storage::kMaxItems) return false;
        }
        return true;
    }

    static std::string whole(const Site& s) {
        std::string out;
        out.reserve(2 * s.units + 9 * s.items.size());
        for (const auto& [k, v] : s.items) shared::site_storage::encode(out, 'S', k, v);
        return out;
    }

    Site* siteOf(std::string_view url) {
        const std::string name = nameOf(url);
        if (name.empty() || dir_.empty()) return nullptr;
        const auto [it, fresh] = sites_.try_emplace(name);
        Site& s = it->second;
        if (!fresh) return &s;
        const std::filesystem::path file = dir_ / name;
        struct stat st{};
        if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || static_cast<uint64_t>(st.st_size) > 4 * shared::site_storage::kMaxUnits) return &s;
        std::ifstream in(file, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        std::vector<shared::site_storage::Change> list;
        // (One that's been damaged: as if there were none.)
        if (!shared::site_storage::decode(text, list) || !put(s.items, s.units, list)) {
            s.items.clear();
            s.units = 0;
        }
        (void)::utimensat(AT_FDCWD, file.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);   // used now (see makeRoom)
        return &s;
    }

    // Beside it first, then in its place: never half a file.
    void write(const std::string& name, Site& s) {
        s.written = Clock::now();
        const std::string file = dir_ / name;
        if (s.items.empty()) {
            if (::unlink(file.c_str()) == 0 || errno == ENOENT) s.dirty = false;
            return;
        }
        const std::string text = whole(s), beside = dir_ / ".new";
        (void)::unlink(beside.c_str());
        const int fd = ::open(beside.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return;   // (still dirty: tried again)
        size_t done = 0;
        while (done < text.size()) {
            const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
            if (n <= 0) break;
            done += static_cast<size_t>(n);
        }
        const bool ok = ::close(fd) == 0 && done == text.size() && ::rename(beside.c_str(), file.c_str()) == 0;
        if (!ok) (void)::unlink(beside.c_str());
        else s.dirty = false;
        makeRoom(name);
    }

    // Each file: when it was last used, its size, where it is.
    [[nodiscard]] std::vector<std::tuple<int64_t, uint64_t, std::string>> files() const {
        std::vector<std::tuple<int64_t, uint64_t, std::string>> out;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
            struct stat st{};
            if (::lstat(it->path().c_str(), &st) == 0 && !S_ISDIR(st.st_mode))
                out.emplace_back(static_cast<int64_t>(st.st_mtime), static_cast<uint64_t>(st.st_size), it->path().string());
        }
        return out;
    }

    void makeRoom(const std::string& but) {
        auto all = files();
        uint64_t total = 0;
        for (const auto& f : all) total += std::get<1>(f);
        if (total <= max_bytes_) return;
        std::ranges::sort(all);
        for (const auto& [when, size, path] : all) {
            if (total <= max_bytes_) break;
            const std::string name = std::filesystem::path(path).filename();
            if (name == but || ::unlink(path.c_str()) != 0) continue;
            total -= size;
            sites_.erase(name);   // (in use here: `but` alone is)
        }
    }

    std::mutex                  mu_;
    std::filesystem::path       dir_;
    uint64_t                    max_bytes_ = kMaxBytes;
    std::map<std::string, Site> sites_;   // those asked for lately, by file name
};

}  // namespace fbx::xfetch
