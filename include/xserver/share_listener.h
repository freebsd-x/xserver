#pragma once
// Folders of this computer shared with others (SMB): what's shared, and the listener on port
// 445 that xsessiond (root) keeps while something is.
//
// The sharing file (root's, everyone may read it), one line each:
//     owner<TAB>UID
//     share<TAB>NAME<TAB>ro|rw<TAB>/absolute/path
// All the shares are one person's folders, the owner's; nothing is shared without an owner who
// isn't root, and none at all while the file has no share.
//
// The sharing passwords (root's alone, /var/db/freebsdx/sharing-passwords): "name:" and 32 hex
// digits of each person's sharing password's NT hash. Never read by xsmbd: given to it on a pipe.
//
// Each connection is its own xsmbd, run as the owner (so the folders' own permissions still
// hold), in Capsicum; at most kMostAtOnce at a time, kMostFromOne from one address.

#include <algorithm>
#include <chrono>
#include <arpa/inet.h>
#include <cctype>
#include <functional>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <map>
#include <netinet/in.h>
#include <optional>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::sharing {

inline constexpr const char* kSharingFile = "/usr/local/etc/freebsdx/sharing";
inline constexpr const char* kPasswordsFile = "/var/db/freebsdx/sharing-passwords";
inline constexpr const char* kServer = "/usr/local/libexec/xsmbd";
// What says on the network that folders are shared (mDNS, WS-Discovery), while they are:
// xannounce.cc.
inline constexpr const char* kAnnouncer = "/usr/local/libexec/xannounce";
inline constexpr size_t kMostShares = 64, kMostAtOnce = 16, kMostFromOne = 4;
// An address whose connections ended for wrong passwords (xsmbd's exit 3) this often in
// kWrongTime is refused until that time has gone by since the first of them.
inline constexpr size_t kMostWrongEnds = 5;
inline constexpr auto kWrongTime = std::chrono::minutes(10);

struct Shared {
    std::string name, path;
    bool writable = false;
    bool mine = false;   // for its owner alone (the line ends "\tmine"); else for everyone with a sharing password
    // And for these people beside the owner (the line ends "\tonly:anna,bob"; `mine` set too).
    std::vector<std::string> people;
    // A guest (no account here) may open it too: the line ends "\tguest"; only a read-only
    // folder for everyone (a line saying so of another is left out).
    bool guest = false;
    bool operator==(const Shared&) const = default;
};
struct Config {
    uid_t owner = 0;
    std::vector<Shared> shares;
};

inline constexpr size_t kMostPeople = 11;   // beside the owner, on one folder (what a message holds)

// A login as the system takes them: a letter or '_' first, then letters, digits, '_', '-', '.';
// 32 at most.
inline bool goodLogin(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!(letter || (i > 0 && ((c >= '0' && c <= '9') || c == '-' || c == '.')))) return false;
    }
    return true;
}

// "only:anna,bob": the people, or nullopt if it doesn't read right (empty, one twice, too many).
inline std::optional<std::vector<std::string>> parsePeople(std::string_view f) {
    if (!f.starts_with("only:")) return std::nullopt;
    f.remove_prefix(5);
    std::vector<std::string> out;
    for (size_t at = 0; at <= f.size();) {
        size_t end = f.find(',', at);
        if (end == std::string_view::npos) end = f.size();
        const std::string_view one = f.substr(at, end - at);
        if (!goodLogin(one) || out.size() >= kMostPeople || std::find(out.begin(), out.end(), one) != out.end()) return std::nullopt;
        out.emplace_back(one);
        at = end + 1;
    }
    return out;
}

inline std::string peopleField(const std::vector<std::string>& people) {
    std::string out = "only:";
    for (size_t i = 0; i < people.size(); ++i) out += (i ? "," : "") + people[i];
    return out;
}

inline std::string sharesText(const std::vector<Shared>& shares) {
    std::string out;
    for (const Shared& s : shares) out += "share\t" + s.name + "\t" + (s.writable ? "rw" : "ro") + "\t" + s.path + (!s.people.empty() ? "\t" + peopleField(s.people) : s.mine ? "\tmine" : s.guest ? "\tguest" : "") + "\n";
    return out;
}

inline bool goodShareName(std::string_view s) {
    if (s.empty() || s.size() > 80) return false;
    if (s.size() == 4 && ::strncasecmp(s.data(), "IPC$", 4) == 0) return false;
    for (const unsigned char c : s)
        if (c < 0x20 || c == 0x7f || std::strchr("\\/:*?\"<>|\t", c)) return false;
    return true;
}

inline bool goodPath(std::string_view p) {
    if (p.size() < 2 || p[0] != '/' || p.size() > 1024) return false;
    if (p.find('\0') != std::string_view::npos || p.find('\n') != std::string_view::npos || p.find('\t') != std::string_view::npos) return false;
    for (size_t at = 0; at <= p.size();) {   // (no "." or ".." parts: the path is what it says)
        size_t end = p.find('/', at);
        if (end == std::string_view::npos) end = p.size();
        const std::string_view part = p.substr(at, end - at);
        if (part == "." || part == "..") return false;
        at = end + 1;
    }
    return true;
}

inline std::vector<std::string_view> fields(std::string_view line) {
    std::vector<std::string_view> out;
    for (size_t at = 0;;) {
        const size_t tab = line.find('\t', at);
        out.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return out;
        at = tab + 1;
    }
}

// What reads right is kept; a line that doesn't is left out, and a share name twice is the first.
inline Config parseConfig(std::string_view text) {
    Config c;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        const auto f = fields(text.substr(at, end - at));
        at = end + 1;
        if (f.size() == 2 && f[0] == "owner") {
            uid_t uid = 0;
            bool digits = !f[1].empty() && f[1].size() <= 10;
            for (const char ch : f[1]) { digits = digits && ch >= '0' && ch <= '9'; uid = uid * 10 + static_cast<uid_t>(ch - '0'); }
            if (digits) c.owner = uid;
        } else if (f.size() >= 4 && f.size() <= 5 && f[0] == "share" && goodShareName(f[1]) && (f[2] == "ro" || f[2] == "rw") && goodPath(f[3])) {
            std::optional<std::vector<std::string>> people;
            const bool guest = f.size() == 5 && f[4] == "guest";
            if (guest && f[2] != "ro") continue;                  // (never a writable one for a guest)
            if (f.size() == 5 && f[4] != "mine" && !guest && !(people = parsePeople(f[4]))) continue;
            const bool twice = std::any_of(c.shares.begin(), c.shares.end(),
                [&](const Shared& s) { return ::strcasecmp(s.name.c_str(), std::string(f[1]).c_str()) == 0; });
            if (!twice && c.shares.size() < kMostShares)
                c.shares.push_back({std::string(f[1]), std::string(f[3]), f[2] == "rw", f.size() == 5 && !guest, people.value_or(std::vector<std::string>{}), guest});
        }
    }
    return c;
}

inline std::string configText(const Config& c) {
    std::string out = "owner\t" + std::to_string(c.owner) + "\n";
    out += sharesText(c.shares);
    return out;
}

// Sharing is on when there's someone's folder to share.
inline bool on(const Config& c) { return c.owner != 0 && !c.shares.empty(); }

// The longest name and path a share has (they travel in one message: protocol/security.h).
inline constexpr size_t kMostName = 47, kMostPath = 199;

// A person's own list, as the desktop asks for it ("share" lines only): every line must read
// right, or none is taken.
inline std::optional<std::vector<Shared>> readShares(std::string_view lines) {
    size_t asked = 0;
    for (size_t at = 0; at < lines.size();) {
        size_t end = lines.find('\n', at);
        if (end == std::string_view::npos) end = lines.size();
        if (end > at) ++asked;
        at = end + 1;
    }
    const Config c = parseConfig(lines);
    if (c.shares.size() != asked) return std::nullopt;
    for (const Shared& s : c.shares)
        if (s.name.size() > kMostName || s.path.size() > kMostPath) return std::nullopt;
    return c.shares;
}


// A folder that may be shared: inside the person's home (not the home itself), and nothing in
// its path hidden (".ssh", ".config": what's kept there is never for other computers).
inline bool shareablePath(std::string_view path, std::string_view home) {
    while (home.size() > 1 && home.back() == '/') home.remove_suffix(1);
    if (!goodPath(path) || !goodPath(home) || path.size() <= home.size() + 1) return false;
    if (path.substr(0, home.size()) != home || path[home.size()] != '/') return false;
    if (path.back() == '/') return false;
    for (size_t at = home.size() + 1; at < path.size();) {
        size_t end = path.find('/', at);
        if (end == std::string_view::npos) end = path.size();
        if (end == at || path[at] == '.') return false;
        at = end + 1;
    }
    return true;
}

// What sharing becomes when `caller` asks for `shares` (EBUSY: someone else on this computer
// shares folders now; only one person's at a time).
inline int changeFor(const Config& now, uid_t caller, const std::vector<Shared>& shares, Config& out) {
    if (caller == 0) return EPERM;
    if (on(now) && now.owner != caller) return EBUSY;
    out = Config{shares.empty() ? 0 : caller, shares};
    return 0;
}

// The passwords file's lines that read right ("name:" + 32 hex digits), as given to xsmbd.
inline std::string goodPasswords(std::string_view text) {
    std::string out;
    size_t kept = 0;
    for (size_t at = 0; at < text.size() && kept < 64;) {
        size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        const size_t colon = line.rfind(':');
        if (colon == std::string_view::npos || colon == 0 || colon > 64 || line.size() - colon - 1 != 32) continue;
        bool ok = true;
        for (size_t i = 0; i < colon; ++i) ok = ok && static_cast<unsigned char>(line[i]) >= 0x20 && line[i] != ':';
        for (size_t i = colon + 1; i < line.size(); ++i) ok = ok && std::isxdigit(static_cast<unsigned char>(line[i]));
        if (ok) { out.append(line); out += '\n'; ++kept; }
    }
    return out;
}

// One person's line in the passwords file: set ("name:" + their hash's 32 hex digits) or, with
// no hash, taken away. Everyone else's lines stay as they were (those that read right).
inline std::string withPassword(std::string_view text, std::string_view login, std::string_view hex) {
    std::string out;
    const std::string kept = goodPasswords(text);
    for (size_t at = 0; at < kept.size();) {
        const size_t end = kept.find('\n', at);
        const std::string_view line = std::string_view(kept).substr(at, end - at);
        at = end + 1;
        if (line.substr(0, line.rfind(':')) != login) { out.append(line); out += '\n'; }
    }
    if (!hex.empty()) { out.append(login); out += ':'; out.append(hex); out += '\n'; }
    return goodPasswords(out);   // (and nothing that doesn't read right: a bad login or hash)
}

inline bool hasPassword(std::string_view text, std::string_view login) {
    const std::string kept = goodPasswords(text);
    for (size_t at = 0; at < kept.size();) {
        const size_t end = kept.find('\n', at);
        const std::string_view line = std::string_view(kept).substr(at, end - at);
        at = end + 1;
        if (line.substr(0, line.rfind(':')) == login) return true;
    }
    return false;
}

inline std::string hexOf(const uint8_t* b, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) { out += d[b[i] >> 4]; out += d[b[i] & 15]; }
    return out;
}

// This computer's name as Windows shows it: the host name's first part, capitals, at most 15.
inline std::string computerName(std::string_view host) {
    std::string out;
    for (const char ch : host.substr(0, host.find('.'))) {
        if (out.size() == 15) break;
        const unsigned char u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) || ch == '-') out += static_cast<char>(std::toupper(u));
    }
    return out.empty() ? "FREEBSDX" : out;
}

// The xsmbd command line for a config (argv[0] first); `owner`: the owner's login, for the
// folders that are theirs alone or theirs and some chosen people's.
inline std::vector<std::string> serverArgs(const Config& c, const std::string& server, const std::string& name, int passwords_fd, const std::string& owner) {
    std::vector<std::string> a = {server, "--name", name, "--passwords-fd", std::to_string(passwords_fd)};
    for (const Shared& s : c.shares) {
        a.insert(a.end(), {"--share", s.name, "--folder", s.path});
        if (!s.writable) a.push_back("--read-only");
        if (s.mine) a.insert(a.end(), {"--only", owner});
        for (const std::string& p : s.people)
            if (p != owner) a.insert(a.end(), {"--only", p});
        if (s.guest && !s.writable && !s.mine) a.push_back("--guest");
    }
    return a;
}

struct ListenerPaths {
    std::string sharing = kSharingFile, passwords = kPasswordsFile, server = kServer;
    std::string announcer = kAnnouncer;   // (empty: not announced)
    // The login of a uid, as the sharing passwords are kept by it (xsessiond's own accounts;
    // none: the system's, getpwuid).
    std::function<std::string(uid_t)> login;
    uint16_t port = 445, mdns_port = 5353, wsd_port = 3702, http_port = 5357, llmnr_port = 5355;
    uint16_t netbios_port = 137;   // (root's: opened here, handed to xannounce)
    bool loopback = false;     // (tests: 127.0.0.1 and ::1 only)
};

class Listener {
public:
    using Paths = ListenerPaths;

    explicit Listener(Paths p = {}) : paths_(std::move(p)) {}
    ~Listener() { close(); }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    // Reads the sharing file again: listening when something is shared, not when nothing is.
    // Connections already going go on (each its own xsmbd) until they end. 0, or an errno.
    int reload() {
        config_ = parseConfig(read(paths_.sharing, 1 << 20));
        if (!on(config_)) { close(); return 0; }
        if (fds_.empty()) {
            int e = 0;
            for (const bool six : {false, true}) {
                const int fd = listenOn(six, e);
                if (fd >= 0) fds_.push_back(fd);
            }
            if (fds_.empty()) return e ? e : EADDRNOTAVAIL;
        }
        announce();
        return 0;
    }

    // Not listening, nor announced.
    void close() {
        for (const int fd : fds_) ::close(fd);
        fds_.clear();
        if (announcer_ > 0) {
            ::kill(announcer_, SIGTERM);   // (it says goodbye first: TTL 0)
            int st = 0;
            while (::waitpid(announcer_, &st, 0) < 0 && errno == EINTR) {}
            announcer_ = 0;
        }
    }
    bool announced() const { return announcer_ > 0; }

    const std::vector<int>& fds() const { return fds_; }
    const Config& config() const { return config_; }
    const Paths& paths() const { return paths_; }
    size_t running() const { return children_.size(); }

    // One of fds() can be read: a connection, served by a new xsmbd (or closed if too many).
    void accept(int lfd) {
        sockaddr_storage from{};
        socklen_t len = sizeof from;
        const int c = ::accept4(lfd, reinterpret_cast<sockaddr*>(&from), &len, SOCK_CLOEXEC);
        if (c < 0) return;
        const std::string who = addressOf(from);
        if (refused(who)) { ::close(c); return; }
        const size_t same = static_cast<size_t>(std::count_if(children_.begin(), children_.end(), [&](const auto& k) { return k.second == who; }));
        if (!on(config_) || children_.size() >= kMostAtOnce || same >= kMostFromOne) { ::close(c); return; }
        const pid_t pid = spawn(c);
        ::close(c);
        if (pid > 0) children_.emplace(pid, who);
    }

    // The xsmbds that ended, collected (and the announcer, if it did: started again at the
    // next reload).
    void reap() {
        if (int st = 0; announcer_ > 0 && ::waitpid(announcer_, &st, WNOHANG) == announcer_) announcer_ = 0;
        for (auto it = children_.begin(); it != children_.end();) {
            int st = 0;
            if (::waitpid(it->first, &st, WNOHANG) == it->first) {
                if (WIFEXITED(st) && WEXITSTATUS(st) == 3) wrongFrom(it->second);
                it = children_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Each connection ended at once (sharing switched off for good).
    void stopAll() {
        for (const auto& [pid, who] : children_) ::kill(pid, SIGTERM);
        for (const auto& [pid, who] : children_) { int st = 0; while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {} }
        children_.clear();
    }

    // Whether connections from `who` are refused now (too many ended for wrong passwords).
    bool refused(const std::string& who) {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = wrong_.begin(); it != wrong_.end();) {
            std::erase_if(it->second, [&](auto t) { return now - t > kWrongTime; });
            it = it->second.empty() ? wrong_.erase(it) : std::next(it);
        }
        const auto f = wrong_.find(who);
        return f != wrong_.end() && f->second.size() >= kMostWrongEnds;
    }

private:
    void wrongFrom(const std::string& who) {
        if (wrong_.size() >= 1024 && !wrong_.count(who)) return;   // (kept small: the oldest go on their own)
        auto& times = wrong_[who];
        if (times.size() < kMostWrongEnds * 2) times.push_back(std::chrono::steady_clock::now());
    }
    std::map<std::string, std::vector<std::chrono::steady_clock::time_point>> wrong_;

    static std::string read(const std::string& path, size_t most) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return {};
        std::string out;
        char b[4096];
        ssize_t n;
        while ((n = ::read(fd, b, sizeof b)) > 0 && out.size() < most) out.append(b, static_cast<size_t>(n));
        ::close(fd);
        return out.size() > most ? std::string{} : out;
    }

    static std::string addressOf(const sockaddr_storage& a) {
        char t[INET6_ADDRSTRLEN] = "";
        if (a.ss_family == AF_INET) ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in&>(a).sin_addr, t, sizeof t);
        if (a.ss_family == AF_INET6) ::inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6&>(a).sin6_addr, t, sizeof t);
        return t;
    }

    int listenOn(bool six, int& e) const {
        const int fd = ::socket(six ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) { e = errno; return -1; }
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        int r;
        if (six) {
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
            sockaddr_in6 a{};
            a.sin6_family = AF_INET6;
            a.sin6_port = htons(paths_.port);
            a.sin6_addr = paths_.loopback ? in6addr_loopback : in6addr_any;
            r = ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        } else {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(paths_.port);
            a.sin_addr.s_addr = htonl(paths_.loopback ? INADDR_LOOPBACK : INADDR_ANY);
            r = ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        }
        if (r != 0 || ::listen(fd, 16) != 0) { e = errno; ::close(fd); return -1; }
        return fd;
    }

    // The child: the passwords on a pipe (read as root, here), then the owner's own rights, then
    // xsmbd with the connection as standard input. Nothing of this process's is kept.
    pid_t spawn(int conn) {
        const passwd* pw = ::getpwuid(config_.owner);
        if (!pw || config_.owner == 0) return -1;
        const std::string user = pw->pw_name;
        const gid_t gid = pw->pw_gid;
        const std::string passwords = goodPasswords(read(paths_.passwords, 65536));
        char host[256] = "";
        ::gethostname(host, sizeof host - 1);
        std::string login = paths_.login ? paths_.login(config_.owner) : "";
        if (login.empty()) login = user;
        const auto args = serverArgs(config_, paths_.server, computerName(host), 3, login);
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) return -1;
        const pid_t pid = ::fork();
        if (pid != 0) { ::close(p[0]); ::close(p[1]); return pid; }
        // (the child: only async-signal-safe calls from here, and exec)
        for (const int sig : {SIGPIPE, SIGCHLD, SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2}) ::signal(sig, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        ::setsid();
        (void)!::write(p[1], passwords.data(), passwords.size());   // (small: fits the pipe)
        ::close(p[1]);
        if (::dup2(conn, 0) < 0 || ::dup2(p[0], 3) < 0) ::_exit(127);
        ::fcntl(0, F_SETFD, 0);                    // (dup2 onto itself keeps close-on-exec)
        ::fcntl(3, F_SETFD, 0);
        const int null = ::open("/dev/null", O_WRONLY);
        if (null >= 0) { ::dup2(null, 1); if (null > 3) ::close(null); }
        ::closefrom(4);
        if (::getuid() == 0) {
            if (::initgroups(user.c_str(), gid) != 0 || ::setgid(gid) != 0 || ::setuid(config_.owner) != 0) ::_exit(126);
            if (::setuid(0) == 0) ::_exit(126);   // (and no way back)
        } else if (::getuid() != config_.owner) {
            ::_exit(126);                          // (tests run as their owner, never as another)
        }
        std::vector<char*> argv;
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        char* env[] = {const_cast<char*>("PATH=/usr/bin:/bin"), nullptr};
        ::execve(argv[0], argv.data(), env);
        ::_exit(127);
    }

    // xannounce, while listening. (It stops being root itself, before it reads the network.)
    void announce() {
        if (announcer_ > 0 || paths_.announcer.empty()) return;
        char host[256] = "";
        ::gethostname(host, sizeof host - 1);
        std::vector<std::string> args = {paths_.announcer, "--name", computerName(host), "--host", host,
                                         "--port", std::to_string(paths_.port), "--mdns-port", std::to_string(paths_.mdns_port),
                                         "--wsd-port", std::to_string(paths_.wsd_port), "--http-port", std::to_string(paths_.http_port),
                                         "--llmnr-port", std::to_string(paths_.llmnr_port)};
        if (paths_.loopback) args.push_back("--loopback");
        // NetBIOS names (UDP 137): the port is root's, so it's opened here and handed over as
        // descriptor 3. Taken already (Samba's nmbd, say): it goes without.
        const int nb = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        bool have_nb = false;
        if (nb >= 0) {
            const int one = 1;
            ::setsockopt(nb, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(paths_.netbios_port);
            a.sin_addr.s_addr = htonl(paths_.loopback ? INADDR_LOOPBACK : INADDR_ANY);
            have_nb = ::bind(nb, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        }
        if (have_nb) args.insert(args.end(), {"--netbios-fd", "3"});
        const pid_t pid = ::fork();
        if (pid < 0) { if (nb >= 0) ::close(nb); return; }
        if (pid > 0) { if (nb >= 0) ::close(nb); announcer_ = pid; return; }
        for (const int sig : {SIGPIPE, SIGCHLD, SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2}) ::signal(sig, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        const int null = ::open("/dev/null", O_RDWR);
        if (null >= 0) { ::dup2(null, 0); ::dup2(null, 1); if (null > 2 && null != nb) ::close(null); }
        if (have_nb) {
            if (::dup2(nb, 3) < 0) ::_exit(127);
            ::fcntl(3, F_SETFD, 0);                // (dup2 onto itself keeps close-on-exec)
        }
        ::closefrom(have_nb ? 4 : 3);
        std::vector<char*> argv;
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        char* env[] = {const_cast<char*>("PATH=/usr/bin:/bin"), nullptr};
        ::execve(argv[0], argv.data(), env);
        ::_exit(127);
    }

    Paths paths_;
    Config config_;
    std::vector<int> fds_;
    pid_t announcer_ = 0;
    std::map<pid_t, std::string> children_;
};

}  // namespace fbx::xserver::sharing
