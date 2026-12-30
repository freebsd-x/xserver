// xsmbd: one SMB connection to one shared folder of this computer (MIT, ours).
//
//   xsmbd [--share NAME --folder PATH [--read-only] [--only USER]... [--guest]]... (--passwords FILE | --passwords-fd N)
//   (--only: that folder is for those people alone; without it, for everyone who can sign in.
//   --guest: a guest, with no account here, may open it too: only a --read-only folder for
//   everyone; guests are let in at all only when some folder is so.)
//         [--name COMPUTER]
//
// The connection is standard input (as from inetd, or xsessiond's listener on port 445). The
// folder and the password file are opened first; then the program enters Capsicum's capability
// mode, with the folder limited to what sharing needs (read only: reading), so whatever a client
// sends, it can reach nothing but that folder and the connection.
//
// From xsessiond the passwords come on a descriptor (it reads root's file and runs this as the
// shares' owner); by hand, from a file. The password file: one line per person, "name:" and the 32 hex digits of their sharing
// password's NT hash (MD4 of its UTF-16), never the password; readable by its owner only, as the
// hash signs in as well as the password would.

#include "xserver/smb/smb_server.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/capsicum.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver::smb;

namespace {

int usage() {
    std::fprintf(stderr, "usage: xsmbd [--share NAME --folder PATH [--read-only] [--only USER]... [--guest]]... (--passwords FILE | --passwords-fd N) [--name COMPUTER]\n");
    return 2;
}

bool goodShareName(const std::string& s) {
    if (s.empty() || s.size() > 80 || s == "IPC$") return false;
    for (const unsigned char c : s)
        if (c < 0x20 || c == 0x7f || std::strchr("\\/:*?\"<>|", c)) return false;
    return true;
}

int hexOf(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The people and their hashes; from a file, nothing if it's anyone else's or others can read it.
bool readPasswords(const char* path, int given_fd, std::vector<Account>& out) {
    std::string text;
    if (given_fd >= 0) {
        char b[4096];
        ssize_t n;
        while ((n = ::read(given_fd, b, sizeof b)) > 0 && text.size() <= 65536) text.append(b, static_cast<size_t>(n));
        ::close(given_fd);
        if (n < 0 || text.size() > 65536) return false;
    } else {
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) { std::perror("xsmbd: the passwords"); return false; }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 077) || st.st_uid != ::geteuid() || st.st_size > 65536) {
            ::close(fd);
            std::fprintf(stderr, "xsmbd: %s must be a file of this user's, readable by it alone\n", path);
            return false;
        }
        text.resize(static_cast<size_t>(st.st_size));
        const ssize_t n = ::read(fd, text.data(), text.size());
        ::close(fd);
        if (n != st.st_size) return false;
    }
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t colon = line.rfind(':');
        if (line.empty() || line[0] == '#' || colon == std::string::npos || colon == 0 || line.size() - colon - 1 != 32) continue;
        Account a;
        a.user = line.substr(0, colon);
        bool ok = true;
        for (int i = 0; i < 16 && ok; ++i) {
            const int hi = hexOf(line[colon + 1 + 2 * i]), lo = hexOf(line[colon + 2 + 2 * i]);
            ok = hi >= 0 && lo >= 0;
            a.nt_hash[i] = static_cast<uint8_t>(hi << 4 | lo);
        }
        if (ok && out.size() < 64) out.push_back(std::move(a));
    }
    ::explicit_bzero(text.data(), text.size());
    return true;
}

// OpenSSL finds its ciphers and its random source on first use, by files and settings that
// capability mode won't open: so each is used once before.
void warmUp() {
    Key k{};
    Preauth p;
    p.add(Bytes(64, 1));
    for (const uint16_t d : {k210, k300, k311}) (void)sessionKeys(d, k, p);
    Bytes m(kHeader + 8, 0);
    std::memcpy(m.data(), "\xFESMB", 4);
    for (const Signing s : {kHmacSha256, kAesCmac, kAesGmac}) sign(s, k, m);
    const CipherKey wide{};
    for (const Cipher c : {kAes128Gcm, kAes128Ccm, kAes256Gcm, kAes256Ccm}) {
        const Bytes sealed = encrypt(wide, 1, m, nullptr, c);
        (void)decrypt(wide, 1, sealed.data(), sealed.size(), c);
    }
    uint8_t r[8];
    RAND_bytes(r, sizeof r);
    (void)ntHash("warm");
}

bool limit(int fd, const cap_rights_t& rights) {
    return ::cap_rights_limit(fd, &rights) == 0 || errno == ENOSYS;
}

}  // namespace

// The exit when a connection was ended for wrong passwords: the listener counts these.
constexpr int kWrongPasswords = 3;

int main(int argc, char** argv) {
    struct Asked { std::string share, folder; bool read_only = false, guest = false; std::vector<std::string> only; };
    std::vector<Asked> asked;
    std::string passwords, name = "FREEBSDX", fd_text;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&](std::string& to) { if (i + 1 >= argc) return false; to = argv[++i]; return true; };
        if (a == "--share") { asked.emplace_back(); if (!value(asked.back().share)) return usage(); }
        else if (a == "--folder") { if (asked.empty() || !asked.back().folder.empty() || !value(asked.back().folder)) return usage(); }
        else if (a == "--read-only") { if (asked.empty()) return usage(); asked.back().read_only = true; }
        else if (a == "--only") { if (asked.empty() || asked.back().only.size() >= 64) return usage(); asked.back().only.emplace_back(); if (!value(asked.back().only.back()) || asked.back().only.back().empty()) return usage(); }
        else if (a == "--guest") { if (asked.empty()) return usage(); asked.back().guest = true; }
        else if (a == "--passwords") { if (!value(passwords)) return usage(); }
        else if (a == "--passwords-fd") { if (!value(fd_text)) return usage(); }
        else if (a == "--name") { if (!value(name)) return usage(); }
        else return usage();
    }
    int passwords_fd = -1;
    if (!fd_text.empty()) {
        char* end = nullptr;
        const long v = std::strtol(fd_text.c_str(), &end, 10);
        if (!end || *end || v < 3 || v > 255) return usage();
        passwords_fd = static_cast<int>(v);
    }
    if (asked.empty() || asked.size() > 64 || passwords.empty() == (passwords_fd < 0) || name.empty() || name.size() > 15) return usage();
    for (const Asked& s : asked) {
        if (!goodShareName(s.share) || s.folder.empty()) return usage();
        if (s.guest && (!s.read_only || !s.only.empty())) {   // (never a writable or someone's own for a guest)
            std::fprintf(stderr, "xsmbd: --guest: only on a --read-only folder for everyone\n");
            return 2;
        }
    }

    int type = 0;
    socklen_t len = sizeof type;
    if (::getsockopt(0, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) {
        std::fprintf(stderr, "xsmbd: standard input must be the connection\n");
        return 2;
    }
    // Each folder, as this user may open it (one gone is left out, the others still shared).
    std::vector<ShareSpec> shares;
    for (const Asked& s : asked) {
        const int dir = ::open(s.folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) { std::fprintf(stderr, "xsmbd: %s: %s\n", s.folder.c_str(), std::strerror(errno)); continue; }
        shares.push_back({s.share, dir, !s.read_only, s.only, s.guest});
    }
    if (shares.empty()) return 1;
    std::vector<Account> accounts;
    if (!readPasswords(passwords.c_str(), passwords_fd, accounts)) return 1;
    if (accounts.empty()) { std::fprintf(stderr, "xsmbd: nobody may sign in\n"); return 1; }
    warmUp();

    // Only these: the folders (reading; writing only those shared so), the connection, stderr.
    for (int fd = 3; fd < 1024; ++fd)   // (nothing else inherited)
        if (std::none_of(shares.begin(), shares.end(), [fd](const ShareSpec& s) { return s.dir == fd; })) ::close(fd);
    for (const ShareSpec& s : shares) {
        cap_rights_t r;
        cap_rights_init(&r, CAP_LOOKUP, CAP_READ, CAP_SEEK, CAP_FSTAT, CAP_FSTATAT, CAP_FSTATFS, CAP_FCNTL, CAP_FCHDIR);
        if (s.writable)
            cap_rights_set(&r, CAP_WRITE, CAP_CREATE, CAP_FTRUNCATE, CAP_FSYNC, CAP_MKDIRAT, CAP_UNLINKAT,
                           CAP_RENAMEAT_SOURCE, CAP_RENAMEAT_TARGET, CAP_FUTIMES);
        if (!limit(s.dir, r)) { std::perror("xsmbd: limits"); return 1; }
    }
    cap_rights_t socket_rights, err_rights;
    cap_rights_init(&socket_rights, CAP_RECV, CAP_SEND, CAP_SHUTDOWN, CAP_GETSOCKOPT, CAP_FSTAT, CAP_EVENT);
    cap_rights_init(&err_rights, CAP_WRITE, CAP_FSTAT);
    if (!limit(0, socket_rights) || !limit(2, err_rights) || ::close(1) != 0) {
        std::perror("xsmbd: limits");
        return 1;
    }
    if (::cap_enter() != 0 && errno != ENOSYS) { std::perror("xsmbd: capability mode"); return 1; }

    const bool guests = std::any_of(shares.begin(), shares.end(), [](const ShareSpec& s) { return s.opensForGuest(); });
    Server server(0, std::move(shares), std::move(accounts), name);
    server.allowGuest(guests);
    const int e = server.run();
    ::shutdown(0, SHUT_RDWR);
    return e == 0 ? 0 : e == EAUTH ? kWrongPasswords : 1;
}
