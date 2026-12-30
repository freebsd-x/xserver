// xarchive — reads an archive for the desktop, in a sandbox of its own: archives come from
// strangers, and the code for a dozen formats and compressions isn't to be trusted with
// more than the one file and a pipe.
//
//   xarchive list|read    0: the archive   1: the pipe (archive_stream.h)
//                         3: the password, then the entries wanted (none: all), each ended by a NUL

#include "xserver/archive_stream.h"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <cerrno>
#include <clocale>
#include <cstring>
#include <iconv.h>
#include <string>
#include <sys/capsicum.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver::archive;

namespace {

void put(const void* p, size_t n) {
    for (const char* at = static_cast<const char*>(p); n > 0;) {
        const ssize_t w = ::write(1, at, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) ::_exit(0);                           // nobody's listening any more
        at += w;
        n -= static_cast<size_t>(w);
    }
}
void put(const Record& r, const std::string& name = {}, const std::string& link = {}) {
    put(&r, sizeof(r));
    put(name.data(), name.size());
    put(link.data(), link.size());
}
[[noreturn]] void fail(Trouble t) {
    Record r;
    r.kind = Kind::Failed;
    r.trouble = t;
    put(r);
    ::_exit(0);
}

bool isUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

// Zip files made by Windows in Korean say their names in CP949.
iconv_t g_korean = reinterpret_cast<iconv_t>(-1);
std::string words(std::string s) {
    if (isUtf8(s)) return s;
    if (g_korean != reinterpret_cast<iconv_t>(-1)) {
        std::string out(s.size() * 3 + 8, '\0');
        char *in = s.data(), *to = out.data();
        size_t left = s.size(), room = out.size();
        (void)::iconv(g_korean, nullptr, nullptr, nullptr, nullptr);
        if (::iconv(g_korean, &in, &left, &to, &room) == 0 && left == 0) { out.resize(out.size() - room); return out; }
    }
    for (char& c : s) if (static_cast<unsigned char>(c) >= 0x80) c = '_';
    return s;
}

// "./a//b/" → "a/b". (What's not a name at all is the reader's to refuse.)
std::string tidy(const std::string& s) {
    std::string out;
    for (size_t at = 0; at <= s.size();) {
        size_t end = s.find('/', at);
        if (end == std::string::npos) end = s.size();
        if (const std::string part = s.substr(at, end - at); !part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
        at = end + 1;
    }
    return out;
}

Trouble why(struct archive* a, Trouble otherwise) {
    const std::string s = archive_error_string(a) ? archive_error_string(a) : "";
    if (s.find("ncorrect passphrase") != std::string::npos) return Trouble::WrongPassword;
    if (s.find("assphrase") != std::string::npos) return Trouble::NeedsPassword;
    return otherwise;
}

}  // namespace

int main(int argc, char** argv) {
    const bool data = argc > 1 && std::strcmp(argv[1], "read") == 0;
    (void)std::setlocale(LC_ALL, "C.UTF-8");
    g_korean = ::iconv_open("UTF-8", "CP949");            // (it reads its tables now)

    std::string asked;
    char buf[65536];
    for (ssize_t n; (n = ::read(3, buf, sizeof(buf))) > 0;) asked.append(buf, static_cast<size_t>(n));
    std::vector<std::string> want;
    for (size_t at = 0; at < asked.size();) {
        const size_t end = asked.find('\0', at);
        if (end == std::string::npos) break;
        want.push_back(asked.substr(at, end - at));
        at = end + 1;
    }
    const std::string password = want.empty() ? "" : want.front();
    if (!want.empty()) want.erase(want.begin());

    // No more than that file, read; that pipe, written; and a bounded amount of memory.
    cap_rights_t r;
    cap_rights_init(&r, CAP_READ, CAP_SEEK, CAP_FSTAT);
    if (::cap_rights_limit(0, &r) != 0) return 1;
    cap_rights_init(&r, CAP_WRITE);
    if (::cap_rights_limit(1, &r) != 0) return 1;
    ::close(3);
    ::close(2);
    const struct rlimit none{0, 0};
#if !__has_feature(address_sanitizer)        // (which takes terabytes of addresses for itself)
    const struct rlimit mem{1536u << 20, 1536u << 20};
    (void)::setrlimit(RLIMIT_AS, &mem);
#endif
    (void)::setrlimit(RLIMIT_CORE, &none);
    if (::cap_enter() != 0) return 1;

    struct archive* a = archive_read_new();
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (!password.empty()) archive_read_add_passphrase(a, password.c_str());
    if (archive_read_open_fd(a, 0, 65536) != ARCHIVE_OK) fail(Trouble::NotAnArchive);

    bool any = false;
    for (;;) {
        struct archive_entry* e = nullptr;
        const int rc = archive_read_next_header(a, &e);
        if (rc == ARCHIVE_EOF) break;
        if (rc < ARCHIVE_WARN) fail(why(a, any ? Trouble::Damaged : Trouble::NotAnArchive));
        any = true;
        const char* raw = archive_entry_pathname(e);
        if (!raw) raw = archive_entry_pathname_utf8(e);
        const std::string name = tidy(words(raw ? raw : ""));
        if (name.empty()) continue;                       // "./" itself
        bool wanted = want.empty();
        for (const auto& w : want)
            if (name == w || (name.size() > w.size() && name[w.size()] == '/' && name.starts_with(w))) { wanted = true; break; }
        if (!wanted) continue;

        Record rec;
        std::string link;
        const auto type = archive_entry_filetype(e);
        if (const char* to = archive_entry_hardlink(e)) { rec.kind = Kind::HardLink; link = tidy(words(to)); }
        else if (type == AE_IFDIR) rec.kind = Kind::Folder;
        else if (type == AE_IFLNK) { rec.kind = Kind::Link; link = words(archive_entry_symlink(e) ? archive_entry_symlink(e) : ""); }
        else rec.kind = type == AE_IFREG || type == 0 ? Kind::File : Kind::Other;
        rec.encrypted = archive_entry_is_encrypted(e) ? 1 : 0;
        rec.mode = static_cast<uint16_t>(archive_entry_perm(e) & 0777);
        rec.size = archive_entry_size_is_set(e) ? archive_entry_size(e) : -1;
        rec.mtime = archive_entry_mtime_is_set(e) ? archive_entry_mtime(e) : 0;
        rec.name = static_cast<uint32_t>(name.size());
        rec.link = static_cast<uint32_t>(link.size());
        if (name.size() > kMostName || link.size() > kMostName) continue;
        put(rec, name, link);
        if (!data || rec.kind != Kind::File) continue;

        // (Holes are written as the zeros they stand for.)
        uint64_t at = 0;
        const auto piece = [&](const void* p, size_t n) {
            const Piece x{static_cast<uint32_t>(n), 0, static_cast<uint64_t>(std::max<la_int64_t>(0, archive_filter_bytes(a, -1)))};
            put(&x, sizeof(x));
            if (n) put(p, n);
            at += n;
        };
        static const char kZeros[65536] = {};
        for (;;) {
            const void* p = nullptr;
            size_t n = 0;
            la_int64_t where = 0;
            const int got = archive_read_data_block(a, &p, &n, &where);
            if (got == ARCHIVE_EOF) {
                // A hole at the end is in no block: the end is only said to be further on. (Left
                // out, a disk image was cut short, and nothing said so.)
                const auto size = static_cast<uint64_t>(std::clamp<la_int64_t>(where, 0, std::max<int64_t>(rec.size, 0)));
                while (at < size) piece(kZeros, std::min<uint64_t>(sizeof(kZeros), size - at));
                break;
            }
            if (got < ARCHIVE_WARN) {
                // In the middle of a file's pieces: an impossible one says it's over.
                // An encrypted file that comes out garbled was opened with the wrong
                // password: old zip encryption checks one byte of it, so 1 wrong one
                // in 256 gets this far.
                const Trouble otherwise = rec.encrypted && !password.empty() ? Trouble::WrongPassword : Trouble::Damaged;
                const Piece end{UINT32_MAX, static_cast<uint32_t>(why(a, otherwise)), 0};
                put(&end, sizeof(end));
                ::_exit(0);
            }
            while (where > 0 && at < static_cast<uint64_t>(where)) piece(kZeros, std::min<uint64_t>(sizeof(kZeros), static_cast<uint64_t>(where) - at));
            for (const char* c = static_cast<const char*>(p); n > 0;) {
                const size_t some = std::min<size_t>(n, kMostPiece);
                piece(c, some);
                c += some;
                n -= some;
            }
        }
        const Piece end{};
        put(&end, sizeof(end));
    }
    if (!any && archive_format(a) == ARCHIVE_FORMAT_EMPTY) fail(Trouble::NotAnArchive);
    Record end;
    end.kind = Kind::End;
    put(end);
    return 0;
}
