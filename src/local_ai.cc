#include "xserver/at_work.h"
#include "xserver/local_ai.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <netinet/in.h>
#include <poll.h>
#include <sha256.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern "C" char** environ;

namespace fbx::xserver::localai {

namespace {

uint64_t sizeOf(const std::string& path) {
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0;
}

// Folders on the way made for the person alone.
bool folderFor(const std::string& file) {
    for (size_t at = file.find('/', 1); at != std::string::npos; at = file.find('/', at + 1))
        if (::mkdir(file.substr(0, at).c_str(), 0700) != 0 && errno != EEXIST && errno != EISDIR && errno != EROFS) return false;
    struct stat st{};
    return ::stat(file.substr(0, file.rfind('/')).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// A program in a group of its own, with nothing of the desktop's open. -1: it didn't start.
pid_t launch(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    posix_spawnattr_t how;
    posix_spawnattr_init(&how);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&how, &none);
    posix_spawnattr_setsigdefault(&how, &all);
    posix_spawnattr_setpgroup(&how, 0);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, argv[0], &fa, &how, argv.data(), environ);
    posix_spawnattr_destroy(&how);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}

// The person's own processes that run one of `programs` with `file` among what they were
// started with.
std::vector<pid_t> running(const std::vector<std::string>& programs, const std::string& file) {
    std::vector<pid_t> out;
    int all[4] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, static_cast<int>(::getuid())};
    size_t len = 0;
    if (::sysctl(all, 4, nullptr, &len, nullptr, 0) != 0) return out;
    std::vector<kinfo_proc> procs(len / sizeof(kinfo_proc) + 16);
    len = procs.size() * sizeof(kinfo_proc);
    if (::sysctl(all, 4, procs.data(), &len, nullptr, 0) != 0) return out;
    procs.resize(len / sizeof(kinfo_proc));
    for (const kinfo_proc& k : procs) {
        int of[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ARGS, k.ki_pid};
        char buf[4096];
        size_t n = sizeof(buf);
        if (k.ki_stat == SZOMB || ::sysctl(of, 4, buf, &n, nullptr, 0) != 0 || n == 0) continue;
        std::vector<std::string> args;
        for (size_t at = 0; at < n; at += args.back().size() + 1) args.emplace_back(buf + at, ::strnlen(buf + at, n - at));
        if (std::find(programs.begin(), programs.end(), args.front()) != programs.end() &&
            std::find(args.begin() + 1, args.end(), file) != args.end()) out.push_back(k.ki_pid);
    }
    return out;
}

// One word of an Exec= line, which goes through /bin/sh: quoted if it has anything in it
// that means something there (the app's in a folder with a space), and "%" as "%%".
std::string execWord(const std::string& w) {
    const bool plain = !w.empty() && std::ranges::all_of(w, [](unsigned char c) { return std::isalnum(c) || c >= 0x80 || std::strchr("/._-+=:,@", c); });
    if (plain) return w;
    std::string out = "\"";
    for (const char c : w) {
        if (c == '"' || c == '\\' || c == '$' || c == '`') out += '\\';
        out += c;
        if (c == '%') out += '%';
    }
    return out + '"';
}

}  // namespace

// (Both at one commit of theirs, so that what's there can't become another file.)
Piece model() {
    return {"models/qwen2.5-1.5b-instruct-q4_k_m.gguf",
            "https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/91cad51170dc346986eccefdc2dd33a9da36ead9/qwen2.5-1.5b-instruct-q4_k_m.gguf",
            "6a1a2eb6d15622bf3c96857206351ba97e1af16c30d7a74ee38970e434e9407e", 1117320736};
}
Piece speech() {
    return {"ggml-base.bin",
            "https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1/ggml-base-q8_0.bin",
            "c577b9a86e7e048a0b7eada054f4dd79a56bbfa911fbdacf900ac5b567cbb7d9", 81768585};
}

int answers(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return 0;
    sockaddr_in to{};
    to.sin_len = sizeof(to);
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::string got;
    pollfd p{fd, POLLOUT, 0};
    bool open = ::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0;
    if (!open && errno == EINPROGRESS && ::poll(&p, 1, 250) == 1) {
        int e = 0;
        socklen_t n = sizeof(e);
        open = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n) == 0 && e == 0;
    }
    if (open) {
        static constexpr char kAsk[] = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        (void)::send(fd, kAsk, sizeof(kAsk) - 1, MSG_NOSIGNAL);
        p.events = POLLIN;
        char buf[256];
        if (::poll(&p, 1, 250) == 1)
            if (const ssize_t n = ::recv(fd, buf, sizeof(buf), 0); n > 0) got.assign(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return !open ? 0 : got.starts_with("HTTP/1.") && got.find(" 200 ") < 12 ? 2 : 1;
}

LocalAi::LocalAi(Places at, Piece model, Piece speech) : at_(std::move(at)), model_(std::move(model)), speech_(std::move(speech)) {}
LocalAi::~LocalAi() { stop(); }

std::string LocalAi::program() const {
    for (const std::string& p : at_.programs)
        if (::access(p.c_str(), X_OK) == 0) return p;
    return {};
}

// (Its sum was looked at when it was fetched, and it only got its name then.)
bool LocalAi::here(const Piece& p) const { return sizeOf(full(p)) == p.bytes; }

Status LocalAi::status() {
    std::unique_lock lk(m_);
    Status s = status_;
    if (server_ > 0) {                                       // (gone since?)
        int how = 0;
        if (::waitpid(server_, &how, WNOHANG) == server_) server_ = -1;
    }
    const bool started = server_ > 0;
    lk.unlock();
    s.program = !program().empty();
    s.speech = here(speech_);
    if (busy_) {
        // (Counted from the file: what does the fetching says nothing.)
        if (s.state == State::Fetching)
            for (const Piece* p : {&model_, &speech_})
                if (p->bytes == s.all) s.done = std::min(s.all, sizeOf(full(*p) + ".part"));
        return s;
    }
    if (s.state == State::Failed) return s;
    s.done = s.all = 0;
    if (!here(model_)) { s.state = State::Absent; return s; }
    const int a = answers(at_.port);
    s.state = a == 2 ? State::Ready : a == 1 || started ? State::Starting : State::Stopped;
    return s;
}

void LocalAi::fail(std::string why) {
    std::lock_guard lk(m_);
    status_.state = State::Failed;
    status_.why = std::move(why);
}

void LocalAi::stop() {
    std::lock_guard lk(m_);
    stopped_ = true;
    if (child_ > 0) ::kill(child_, SIGTERM);
}

bool LocalAi::get(const Piece& p) {
    if (here(p)) return true;
    const std::string to = full(p), part = to + ".part";
    if (!folderFor(to)) { fail("Its folder couldn't be made."); return false; }
    if (sizeOf(part) > p.bytes) ::unlink(part.c_str());
    struct statvfs disk{};
    if (::statvfs(to.substr(0, to.rfind('/')).c_str(), &disk) == 0 &&
        static_cast<uint64_t>(disk.f_bavail) * disk.f_frsize < p.bytes - sizeOf(part) + at_.spare) {
        fail("There isn't enough room on the disk.");
        return false;
    }
    if (sizeOf(part) < p.bytes) {
        std::vector<std::string> args = at_.fetcher;
        // (-r: on from what's there; -R: what came is kept when it breaks off; -S: only a file of that size.)
        for (const std::string& a : {std::string("-q"), std::string("-r"), std::string("-R"), std::string("-T"), std::string("60"),
                                     std::string("-S"), std::to_string(p.bytes), std::string("-o"), part, p.url})
            args.push_back(a);
        pid_t pid = -1;
        {
            std::lock_guard lk(m_);
            if (stopped_) return false;
            status_ = {State::Fetching, sizeOf(part), p.bytes, false, false, {}};
            pid = child_ = launch(args);
        }
        if (pid < 0) { fail("The download couldn't be started."); return false; }
        // (More than it should be, whatever its server said: enough.)
        int how = 0;
        for (pid_t r = 0; r == 0;) {
            r = ::waitpid(pid, &how, WNOHANG);
            if (r < 0 && errno == EINTR) r = 0;
            if (r != 0) break;
            if (sizeOf(part) > p.bytes) ::kill(pid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        { std::lock_guard lk(m_); child_ = -1; }
        if (stopped_) return false;
        if (sizeOf(part) != p.bytes) {
            fail(sizeOf(part) == 0 ? "It couldn't be downloaded. Look at the network, then try again."
                                   : "The download broke off. Try again: it goes on from there.");
            if (sizeOf(part) > p.bytes) ::unlink(part.c_str());
            return false;
        }
    }
    {
        std::lock_guard lk(m_);
        status_ = {State::Checking, p.bytes, p.bytes, false, false, {}};
    }
    char sum[SHA256_DIGEST_STRING_LENGTH] = {};
    if (!::SHA256_File(part.c_str(), sum) || p.sha256 != sum) {
        ::unlink(part.c_str());
        fail("What was downloaded isn't the expected file, so it was deleted.");
        return false;
    }
    if (::chmod(part.c_str(), 0600) != 0 || ::rename(part.c_str(), to.c_str()) != 0) {
        fail("It couldn't be put in its place.");
        return false;
    }
    return true;
}

bool LocalAi::setUp(bool with_speech) {
    if (busy_.exchange(true)) return false;
    const AtWork at_work;                                     // (gigabytes: an hour, it may be)
    {
        std::lock_guard lk(m_);
        stopped_ = false;
        status_ = {State::Checking, 0, 0, false, false, {}};
    }
    bool ok = get(model_) && (!with_speech || get(speech_));
    if (ok) {
        // At each sign-in, by the desktop's list of those.
        const std::string to = entry(), next = to + ".new";
        ok = folderFor(to);
        if (ok) {
            std::ofstream f(next, std::ios::trunc);
            f << "[Desktop Entry]\nType=Application\nName=Assistant's AI on this computer\nExec=";
            for (size_t i = 0; i < at_.helper.size(); ++i) f << (i ? " " : "") << execWord(at_.helper[i]);
            f << "\nOnlyShowIn=FreeBSD-X;\n";
            f.close();
            ok = !f.fail() && ::rename(next.c_str(), to.c_str()) == 0;
        }
        if (!ok) fail("It's here, but can't be started at sign-in.");
    }
    if (ok || stopped_) {
        std::lock_guard lk(m_);
        status_ = {};
    }
    busy_ = false;
    return ok;
}

bool LocalAi::start() {
    if (busy_ || !here(model_)) return false;
    if (answers(at_.port) != 0) return true;                 // (there already)
    if (program().empty() || at_.helper.empty() || ::access(at_.helper.front().c_str(), X_OK) != 0) {
        fail("The program that runs it isn't on this computer.");
        return false;
    }
    std::lock_guard lk(m_);
    int how = 0;
    if (server_ > 0 && ::waitpid(server_, &how, WNOHANG) == server_) server_ = -1;   // (it ended since)
    if (server_ > 0) return true;
    status_ = {};
    server_ = launch(at_.helper);
    return server_ > 0;
}

bool LocalAi::remove(bool speech_too) {
    if (busy_.exchange(true)) return false;
    {
        std::lock_guard lk(m_);
        status_ = {};
        if (server_ > 0) {                                   // (with what it started: a group of its own)
            ::kill(-server_, SIGTERM);
            int how = 0;
            for (int i = 0; i < 50 && ::waitpid(server_, &how, WNOHANG) == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            server_ = -1;
        }
    }
    // The one started at sign-in isn't ours to wait for: it went on, with the deleted file's
    // gigabyte, until the person signed out.
    for (int i = 0; i < 50; ++i) {
        const auto left = running(at_.programs, full(model_));
        if (left.empty()) break;
        if (i == 0) for (const pid_t p : left) ::kill(p, SIGTERM);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    bool ok = true;
    const auto gone = [&](const std::string& path) { ok &= ::unlink(path.c_str()) == 0 || errno == ENOENT; };
    gone(entry());
    for (const Piece* p : {&model_, &speech_}) {
        if (p == &speech_ && !speech_too) continue;
        gone(full(*p));
        gone(full(*p) + ".part");
    }
    if (!ok) fail("Not all of it could be deleted.");
    busy_ = false;
    return ok;
}

}  // namespace fbx::xserver::localai
