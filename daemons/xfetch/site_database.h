#pragma once
// IndexedDB's records between the browser's runs: a SQLite file for each address, in a folder
// only the user can read, beside what localStorage keeps (site_storage.h, whose names for
// addresses these are). It holds spaces of records in the order of their keys' bytes and
// answers what xweb's script_idb.h asks; what the records mean is the page's side's to know.
// On one thread at a time (xfetch has one for it: a big write mustn't hold up the network).
#include "site_storage.h"

#include "shared/idb_locks.h"

#include <sqlite3.h>
#include <sys/statvfs.h>

#include <cstdint>
#include <list>
#include <memory>

namespace fbx::xfetch {

class SiteDatabases {
public:
    static constexpr int64_t  kMaxPages = 262144;            // of 4 KB: 1 GB for an address
    static constexpr uint64_t kLeaveFree = 1024ull << 20;    // of the disk: with less left, nothing more is written
    static constexpr size_t   kReplyBytes = 8u << 20;        // about the most a range gives at once
    static constexpr size_t   kOpen = 8;                     // files open at once

    bool open(const std::filesystem::path& dir, uint64_t leave_free = kLeaveFree) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        struct stat st{};
        if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || ::chmod(dir.c_str(), 0700) != 0) return false;
        dir_ = dir;
        leave_free_ = leave_free;
        return true;
    }

    // The answer to a page's request, or nothing: not a request, no room, or a file that can't be used.
    [[nodiscard]] std::optional<std::string> ask(std::string_view url, std::string_view request) {
        const std::string name = SiteStorage::nameOf(url);
        if (name.empty() || dir_.empty() || request.empty()) return std::nullopt;
        if (request.front() == 'L' || request.front() == 'U') return turn(name, request);
        // (Nothing kept there, and only asked: no file is made for that.)
        const bool write = request.front() == 'W';
        Site* s = siteOf(name, write);
        if (!s) return write ? std::nullopt : nothing(request);
        In r{request.substr(1)};
        switch (request.front()) {
            case 'R': return range(*s, r);
            case 'M': return many(*s, r);
            case 'N': return count(*s, r);
            case 'W': return change(*s, r);
        }
        return std::nullopt;
    }

    // Every address's gone. False if one couldn't be removed.
    bool clear() {
        sites_.clear();
        if (dir_.empty()) return true;
        bool gone = true;
        std::error_code ec;
        std::vector<std::filesystem::path> all;
        for (std::filesystem::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) all.push_back(it->path());
        for (const auto& p : all) gone = ::unlink(p.c_str()) == 0 && gone;
        return gone;
    }

private:
    struct Closer {
        void operator()(sqlite3* db) const { (void)sqlite3_close_v2(db); }
        void operator()(sqlite3_stmt* st) const { (void)sqlite3_finalize(st); }
    };
    using Statement = std::unique_ptr<sqlite3_stmt, Closer>;
    struct Site {
        std::string                          name;
        std::unique_ptr<sqlite3, Closer>     db;
        std::map<std::string, Statement>     made;   // (after db: finalized before it's closed)
        sqlite3_stmt* get(const char* sql) {
            auto& st = made[sql];
            if (!st) {
                sqlite3_stmt* p = nullptr;
                if (sqlite3_prepare_v2(db.get(), sql, -1, &p, nullptr) != SQLITE_OK) return nullptr;
                st.reset(p);
            }
            (void)sqlite3_reset(st.get());
            (void)sqlite3_clear_bindings(st.get());
            return st.get();
        }
        bool run(const char* sql) { return sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    };
    struct In {
        std::string_view in;
        bool             bad = false;
        uint8_t byte() {
            if (in.empty()) { bad = true; return 0; }
            const auto b = static_cast<uint8_t>(in.front());
            in.remove_prefix(1);
            return b;
        }
        uint32_t num() {
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(byte()) << (8 * i);
            return v;
        }
        std::string_view str() {
            const uint32_t n = num();
            if (bad || n > in.size()) { bad = true; return {}; }
            const std::string_view s = in.substr(0, n);
            in.remove_prefix(n);
            return s;
        }
        [[nodiscard]] bool done() const { return !bad && in.empty(); }
    };
    static void num(std::string& out, uint32_t v) { for (int i = 0; i < 4; ++i) out += static_cast<char>((v >> (8 * i)) & 0xFF); }
    static void str(std::string& out, std::string_view s) { num(out, static_cast<uint32_t>(s.size())); out += s; }
    static void bind(sqlite3_stmt* st, int at, std::string_view s) {
        // (An empty one is a blob of nothing, not NULL. The request outlives the statement's use.)
        (void)sqlite3_bind_blob64(st, at, s.empty() ? "" : s.data(), s.size(), SQLITE_STATIC);
    }
    static std::string_view column(sqlite3_stmt* st, int at) {
        const void* p = sqlite3_column_blob(st, at);
        return p ? std::string_view(static_cast<const char*>(p), static_cast<size_t>(sqlite3_column_bytes(st, at))) : std::string_view{};
    }

    // Turns (shared/idb_locks.h): asked for, with a record to read once it's had; or done with.
    std::optional<std::string> turn(const std::string& name, std::string_view request) {
        In r{request.substr(1)};
        const std::string token(r.str());
        if (request.front() == 'U') {
            if (!r.done()) return std::nullopt;
            locks_.done(name + "/" + token);
            return std::string{};
        }
        const std::string database(r.str());
        const uint8_t     mode = r.byte();
        std::vector<std::string> scope;
        for (uint32_t n = r.num(); n-- && !r.bad;) scope.emplace_back(r.str());
        const std::string_view space = r.str(), key = r.str();
        if (!r.done() || mode > 2) return std::nullopt;
        if (!locks_.ask(name + "/" + token, name + "/" + database, static_cast<shared::IdbLocks::Mode>(mode), std::move(scope))) return std::string(1, '\0');
        std::string one;
        str(one, space);
        num(one, 1);
        str(one, key);
        Site* s = siteOf(name, false);
        const auto got = s ? many(*s, In{one}) : std::optional(std::string(1, '\0'));
        return got ? std::optional("\1" + *got) : std::nullopt;
    }

    static std::optional<std::string> nothing(std::string_view request) {
        In r{request.substr(1)};
        std::string out;
        if (request.front() == 'R') {
            (void)r.str(), (void)r.str(), (void)r.str(), (void)r.byte(), (void)r.num();
            out = std::string(5, '\0');
        } else if (request.front() == 'N') {
            (void)r.str(), (void)r.str(), (void)r.str();
            out = std::string(4, '\0');
        } else if (request.front() == 'M') {
            (void)r.str();
            for (uint32_t n = r.num(); n-- && !r.bad;) (void)r.str(), out += '\0';
        } else {
            return std::nullopt;
        }
        return r.done() ? std::optional(out) : std::nullopt;
    }

    Site* siteOf(const std::string& name, bool make) {
        for (auto it = sites_.begin(); it != sites_.end(); ++it)
            if (it->name == name) {
                sites_.splice(sites_.begin(), sites_, it);
                return &sites_.front();
            }
        const std::string file = dir_ / name;
        struct stat st{};
        const bool there = ::lstat(file.c_str(), &st) == 0;
        if (there ? !S_ISREG(st.st_mode) : !make) return nullptr;
        if (!there) {   // (made here, so that it's never anyone else's to read)
            const int fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0) return nullptr;
            ::close(fd);
        }
        for (int again = 0; again < 2; ++again) {
            Site s{name, nullptr, {}};
            sqlite3* db = nullptr;
            const int opened = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_NOFOLLOW, nullptr);
            s.db.reset(db);
            if (opened == SQLITE_OK) {
                (void)sqlite3_busy_timeout(db, 2000);
                // (A log written ahead, so that a change doesn't wait for the disk: with the power
                // gone the last ones may be lost, but none is half there. This process alone has it.)
                const bool good = s.run("PRAGMA trusted_schema=OFF; PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA journal_size_limit=8388608;") &&
                                  s.run(("PRAGMA max_page_count=" + std::to_string(kMaxPages)).c_str()) &&
                                  s.run("CREATE TABLE IF NOT EXISTS records (space BLOB NOT NULL, key BLOB NOT NULL, value BLOB NOT NULL, PRIMARY KEY (space, key)) WITHOUT ROWID");
                if (good) {
                    sites_.push_front(std::move(s));
                    if (sites_.size() > kOpen) sites_.pop_back();
                    return &sites_.front();
                }
                const int why = sqlite3_errcode(db) & 0xFF;
                if (why != SQLITE_NOTADB && why != SQLITE_CORRUPT) return nullptr;
            }
            // Damaged: begun again, as if there were none.
            s.db.reset();
            if (opened != SQLITE_OK || ::truncate(file.c_str(), 0) != 0) return nullptr;
            for (const char* beside : {"-journal", "-wal", "-shm"}) (void)::unlink((file + beside).c_str());
        }
        return nullptr;
    }

    static std::optional<std::string> range(Site& s, In r) {
        const std::string_view space = r.str(), lo = r.str(), hi = r.str();
        const uint8_t  flags = r.byte();
        const uint32_t limit = r.num();
        if (!r.done()) return std::nullopt;
        std::string sql = std::string("SELECT key") + (flags & 2 ? "" : ", value") + " FROM records WHERE space=?1 AND key>=?2" + (hi.empty() ? "" : " AND key<?3") + " ORDER BY key" + (flags & 1 ? " DESC" : "");
        sqlite3_stmt* st = s.get(sql.c_str());
        if (!st) return std::nullopt;
        bind(st, 1, space);
        bind(st, 2, lo);
        if (!hi.empty()) bind(st, 3, hi);
        std::string list;
        uint32_t n = 0;
        bool more = false;
        int step;
        while ((step = sqlite3_step(st)) == SQLITE_ROW) {
            if ((limit && n >= limit) || list.size() > kReplyBytes) {
                more = true;
                break;
            }
            str(list, column(st, 0));
            str(list, flags & 2 ? std::string_view{} : column(st, 1));
            ++n;
        }
        (void)sqlite3_reset(st);
        if (!more && step != SQLITE_DONE) return std::nullopt;
        std::string out(1, static_cast<char>(more));
        num(out, n);
        return out + list;
    }

    static std::optional<std::string> many(Site& s, In r) {
        const std::string_view space = r.str();
        sqlite3_stmt* st = s.get("SELECT value FROM records WHERE space=?1 AND key=?2");
        std::string out;
        for (uint32_t n = r.num(); n-- && !r.bad;) {
            const std::string_view key = r.str();
            if (r.bad || !st) return std::nullopt;
            (void)sqlite3_reset(st);
            bind(st, 1, space);
            bind(st, 2, key);
            const int step = sqlite3_step(st);
            if (step != SQLITE_ROW && step != SQLITE_DONE) return std::nullopt;
            out += static_cast<char>(step == SQLITE_ROW);
            if (step == SQLITE_ROW) str(out, column(st, 0));
        }
        if (st) (void)sqlite3_reset(st);
        return r.done() ? std::optional(out) : std::nullopt;
    }

    static std::optional<std::string> count(Site& s, In r) {
        const std::string_view space = r.str(), lo = r.str(), hi = r.str();
        sqlite3_stmt* st = s.get(hi.empty() ? "SELECT count(*) FROM records WHERE space=?1 AND key>=?2" : "SELECT count(*) FROM records WHERE space=?1 AND key>=?2 AND key<?3");
        if (!r.done() || !st) return std::nullopt;
        bind(st, 1, space);
        bind(st, 2, lo);
        if (!hi.empty()) bind(st, 3, hi);
        if (sqlite3_step(st) != SQLITE_ROW) return std::nullopt;
        std::string out;
        num(out, static_cast<uint32_t>(std::min<int64_t>(sqlite3_column_int64(st, 0), UINT32_MAX)));
        (void)sqlite3_reset(st);
        return out;
    }

    std::optional<std::string> change(Site& s, In r) const {
        struct statvfs fs{};
        if (::statvfs(dir_.c_str(), &fs) == 0 && static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize < leave_free_ + r.in.size()) return std::nullopt;
        if (!s.run("BEGIN IMMEDIATE")) return std::nullopt;
        bool good = true;
        for (uint32_t n = r.num(); good && n-- && !r.bad;) {
            const uint8_t op = r.byte();
            const std::string_view space = r.str();
            sqlite3_stmt* st = nullptr;
            std::string end;
            if (op == 'S' || op == 'D') {
                const std::string_view key = r.str(), value = op == 'S' ? r.str() : std::string_view{};
                st = r.bad ? nullptr : s.get(op == 'S' ? "INSERT OR REPLACE INTO records VALUES (?1, ?2, ?3)" : "DELETE FROM records WHERE space=?1 AND key=?2");
                if (st) {
                    bind(st, 1, space);
                    bind(st, 2, key);
                    if (op == 'S') bind(st, 3, value);
                }
            } else if (op == 'X') {
                if ((st = s.get("DELETE FROM records WHERE space=?1"))) bind(st, 1, space);
            } else if (op == 'P' && !space.empty() && static_cast<unsigned char>(space.back()) < 0xFF) {
                end = space;
                end.back() = static_cast<char>(end.back() + 1);
                if ((st = s.get("DELETE FROM records WHERE space>=?1 AND space<?2"))) {
                    bind(st, 1, space);
                    bind(st, 2, end);
                }
            }
            good = st && !r.bad && sqlite3_step(st) == SQLITE_DONE;
            if (st) (void)sqlite3_reset(st);
        }
        if (good && r.done() && s.run("COMMIT")) return std::string{};
        (void)s.run("ROLLBACK");
        return std::nullopt;
    }

    std::filesystem::path dir_;
    uint64_t              leave_free_ = kLeaveFree;
    std::list<Site>       sites_;   // open, the last used first
    shared::IdbLocks      locks_;   // of every address
};

}  // namespace fbx::xfetch
