#include "xserver/aside.h"
#include "xserver/administers.h"
#include "xserver/terminal_service.h"
#include "xserver/async_shell.h"
#include "xserver/media_folder_service.h"
#include "xserver/peer_identity.h"
#include "xserver/unique_fd.h"
#include <sys/stat.h>
#include <thread>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <algorithm>
#include <iostream>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <vector>
#include <termios.h>
#include <libutil.h>
#include <pwd.h>
#include <string>   // forkpty on FreeBSD

// Forward-declared broadcast helper from xbus_dispatcher.cc
namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

using namespace shared;

// ── Static state ──────────────────────────────────────────────────────────────

std::mutex                              TerminalService::sessions_mutex_;
std::unordered_map<uint32_t,
    TerminalService::Session>           TerminalService::sessions_;
std::atomic<uint32_t>                  TerminalService::next_id_{1};

// ── Helpers ───────────────────────────────────────────────────────────────────

// `ended`: the session whose shell has just ended, said in the payload's first
// four bytes (a TerminalSessionIdRequest), for the Terminal to close its tab;
// 0 for any other change. (Older apps read no payload: only the list.)
void TerminalService::broadcastChanged(uint32_t ended) noexcept {
    XBusMessage msg{};
    msg.magic_ = XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Terminal",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_         = static_cast<uint32_t>(TerminalOpcode::SessionChanged);
    msg.transaction_id_ = 0;
    TerminalSessionIdRequest req{};
    req.session_id_ = ended;
    std::memcpy(msg.payload_, &req, sizeof(req));
    BroadcastXBusMessage(msg);
}

// What may wait for a program that isn't reading; more isn't taken.
static constexpr size_t kMostTyped = 16u << 20;

// The session's thread: reads master_fd into ≤248-byte OutputChunks for the attached
// clients, and writes what was typed as the program takes it (the event loop did, and the
// whole desktop waited with it for a program that didn't read). master_fd never waits, and
// this thread alone closes it: closing one that is being read hangs up on nobody.
void TerminalService::readerLoop(uint32_t session_id, int master_fd,
                                  std::shared_ptr<UniqueFd> wake,
                                  std::shared_ptr<std::atomic<bool>> running) noexcept {
    uint8_t buf[248];
    while (running->load()) {
        bool typed = false;
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (const auto it = sessions_.find(session_id); it != sessions_.end()) typed = !it->second.typed.empty();
        }
        pollfd on[2] = {{master_fd, static_cast<short>(typed ? POLLIN | POLLOUT : POLLIN), 0}, {wake->get(), POLLIN, 0}};
        if (::poll(on, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (on[1].revents != 0) {
            eventfd_t told = 0;
            (void)::eventfd_read(wake->get(), &told);
        }
        if (on[0].revents & POLLOUT) {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (const auto it = sessions_.find(session_id); it != sessions_.end()) {
                std::string& waiting = it->second.typed;
                const ssize_t w = ::write(master_fd, waiting.data(), std::min<size_t>(waiting.size(), 4096));
                if (w > 0) waiting.erase(0, static_cast<size_t>(w));
            }
        }
        if (!(on[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
        const ssize_t n = ::read(master_fd, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) break;   // PTY closed / EOF

        TerminalDataChunk chunk{};
        chunk.session_id_ = session_id;
        chunk.size_       = static_cast<uint32_t>(n);
        std::memcpy(chunk.data_, buf, static_cast<size_t>(n));

        XBusMessage msg{};
        msg.magic_ = XBUS_MAGIC;
        std::strncpy(msg.service_name_, "com.freebsdx.Terminal",
                     sizeof(msg.service_name_) - 1);
        msg.opcode_         = static_cast<uint32_t>(TerminalOpcode::OutputChunk);
        msg.transaction_id_ = 0;
        std::memcpy(msg.payload_, &chunk, sizeof(chunk));

        // Deliver to each attached client
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(session_id);
        if (it == sessions_.end()) break;

        it->second.last_active = static_cast<uint32_t>(std::time(nullptr));
        for (auto& client : it->second.attached_clients) {
            (void)client->sendSurely(
                {reinterpret_cast<const uint8_t*>(&msg), sizeof(msg)});
        }
    }
    // The PTY's other side is closed: its shell has ended (`exit`, Ctrl+D). The session
    // goes, the shell is reaped, and it is said, so that the Terminal closes its tab (it
    // used to stay, showing the `exit`, taking keys to no one). Or the session was
    // destroyed, and is gone already: closing the master hangs up on what runs in it.
    pid_t pid = -1;
    bool ended = false;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        if (const auto it = sessions_.find(session_id); it != sessions_.end()) {
            ended = true;
            pid = it->second.pid;
            sessions_.erase(it);
        }
    }
    ::close(master_fd);
    if (!ended) return;
    if (pid > 0) (void)::waitpid(pid, nullptr, 0);
    std::cout << "[TerminalService] Session " << session_id << " ended\n";
    broadcastChanged(session_id);
}

TerminalService::Session* TerminalService::reach(uint32_t id, bool code) noexcept {
    const auto it = sessions_.find(id);
    return it != sessions_.end() && it->second.code == code ? &it->second : nullptr;
}

// xopen, beside the compositor (as BROWSER is set to in sessions), or "". (Not found by /proc:
// FreeBSD seldom has one, and every link clicked was refused.)
static std::string opener() {
    const std::string& dir = peer::ownDirectory();
    const std::string path = dir + "xopen";
    return !dir.empty() && ::access(path.c_str(), X_OK) == 0 ? path : std::string();
}

uint32_t TerminalService::doCreate(const std::string& name,
                                    uint16_t cols, uint16_t rows, const std::string& folder,
                                    const std::string& command) noexcept {
    if (cols == 0) cols = 80;
    if (rows == 0) rows = 24;

    struct winsize ws{};
    ws.ws_col = cols;
    ws.ws_row = rows;

    auto wake = std::make_shared<UniqueFd>(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!wake->isValid()) return 0;

    int master_fd = -1;
    const std::string browser = opener();
    pid_t pid = ::forkpty(&master_fd, nullptr, nullptr, &ws);
    if (pid < 0) {
        std::cerr << "[TerminalService] forkpty failed\n";
        return 0;
    }
    if (pid == 0) {
        // Child: exec the user's preferred shell. Nothing of the desktop's goes with it (its
        // sound device did: held by whatever was started in a terminal, for as long as that ran),
        // nor what it does with signals: a pipe nobody reads any more ends a program, as anywhere.
        ::closefrom(3);
        ::signal(SIGPIPE, SIG_DFL);
        sigset_t none;
        ::sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        ::setenv("TERM", "xterm-256color", 1);
        ::setenv("COLORTERM", "truecolor", 1);   // (the terminal draws 24-bit colour)
        // A program opening a browser (Claude Code's sign-in, xdg-open) opens this
        // desktop's: xopen, beside the compositor, asks the shell for the Browser.
        if (!::getenv("BROWSER") && !browser.empty()) ::setenv("BROWSER", browser.c_str(), 1);
        // (XBUS_SOCKET: inherited from the compositor, which set it to its own.)
        // Text is UTF-8 on this desktop: a session started without a locale (from
        // the compositor's own environment) would have shells show Hangul as raw bytes.
        const char* lang = ::getenv("LANG");
        if ((!lang || !*lang) && !::getenv("LC_ALL") && !::getenv("LC_CTYPE")) ::setenv("LANG", "C.UTF-8", 1);
        // In the user's home folder, as a terminal starts: not wherever the compositor was
        // started from (startx runs it from the build tree).
        const char* home = ::getenv("HOME");
        if (!home || !*home) {
            const struct passwd* pw = ::getpwuid(::getuid());
            home = pw ? pw->pw_dir : nullptr;
        }
        if (!folder.empty()) {
            if (::chdir(folder.c_str()) != 0) ::_exit(1);      // (never somewhere else instead)
            ::setenv("PWD", folder.c_str(), 1);
        } else if (home && *home && ::chdir(home) == 0) {
            ::setenv("PWD", home, 1);
        }
        if (!command.empty()) {
            // (Read by a program, not a person: no colours, no line written over itself.)
            ::setenv("TERM", "dumb", 1);
            ::execl("/bin/sh", "sh", "-c", command.c_str(), nullptr);
            ::_exit(1);
        }
        const char* shell = ::getenv("SHELL");
        if (!shell || shell[0] == '\0') shell = "/bin/sh";
        ::execl(shell, shell, nullptr);
        ::execlp("sh", "sh", nullptr);
        ::_exit(1);
    }

    // (Kept from what the desktop starts: a copy there would keep the session from hanging up.)
    (void)::fcntl(master_fd, F_SETFD, FD_CLOEXEC);
    (void)::fcntl(master_fd, F_SETFL, ::fcntl(master_fd, F_GETFL) | O_NONBLOCK);

    uint32_t id = next_id_.fetch_add(1);
    auto running = std::make_shared<std::atomic<bool>>(true);

    Session session;
    session.id          = id;
    session.name        = name.empty()
                            ? ("session-" + std::to_string(id))
                            : name;
    session.pid         = pid;
    session.master_fd   = master_fd;
    session.created     = static_cast<uint32_t>(std::time(nullptr));
    session.last_active = session.created;
    session.running     = running;
    session.wake        = wake;
    session.code        = !folder.empty();

    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        sessions_.emplace(id, std::move(session));
    }

    // Start reader thread (detached — lifetime managed via `running` flag)
    aside([session_id = id, master_fd, wake, running] {
        readerLoop(session_id, master_fd, wake, running);
    });

    std::cout << "[TerminalService] Created session " << id
              << " (pid=" << pid << ")\n";
    broadcastChanged();
    return id;
}

void TerminalService::doDestroy(uint32_t id) noexcept {
    pid_t pid = -1;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) return;
        pid = it->second.pid;
        if (pid > 0) ::kill(pid, SIGTERM);
        it->second.running->store(false);
        (void)::eventfd_write(it->second.wake->get(), 1);   // (its thread closes the master)
        sessions_.erase(it);
    }
    std::cout << "[TerminalService] Destroyed session " << id << "\n";
    // An interactive shell ignores SIGTERM and ends as the terminal hangs up; one that
    // does neither within two seconds is ended.
    if (pid > 0) aside([pid] {
        for (int i = 0; i < 40; ++i) {
            if (::waitpid(pid, nullptr, WNOHANG) != 0) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        ::kill(pid, SIGKILL);
        (void)::waitpid(pid, nullptr, 0);
    });
}

std::string TerminalService::busyWith() noexcept {
    std::vector<std::pair<int, pid_t>> front;                    // who has the terminal, and its shell
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (const auto& [id, s] : sessions_) {
            int group = 0;
            if (::ioctl(s.master_fd, TIOCGPGRP, &group) == 0 && group > 0 && group != s.pid) front.emplace_back(group, s.pid);
        }
    }
    for (const auto& [group, shell] : front) {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, group};
        size_t size = 0;
        if (::sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0 || size == 0) continue;
        std::vector<kinfo_proc> in(size / sizeof(kinfo_proc) + 8);
        size = in.size() * sizeof(kinfo_proc);
        if (::sysctl(mib, 4, in.data(), &size, nullptr, 0) != 0) continue;
        in.resize(size / sizeof(kinfo_proc));
        std::erase_if(in, [](const kinfo_proc& p) { return p.ki_stat == SZOMB; });
        if (in.empty()) continue;
        const auto first = std::find_if(in.begin(), in.end(), [group](const kinfo_proc& p) { return p.ki_pid == group; });
        std::string name = first != in.end() ? first->ki_comm : in.front().ki_comm;
        // A shell started in the shell, alone: it waits for a command as well.
        static constexpr std::string_view kShells[] = {"sh", "bash", "zsh", "fish", "csh", "tcsh", "ksh", "ksh93", "mksh", "dash"};
        if (in.size() == 1 && std::ranges::find(kShells, name) != std::end(kShells)) continue;
        return name;
    }
    return {};
}

// ── ProcessMessage ─────────────────────────────────────────────────────────────

bool TerminalService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                      const XBusMessage& msg, UniqueFd* fd) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Terminal") != 0)
        return false;

    // A link clicked in the terminal (the app is sandboxed: it can't run xopen,
    // nor write the page xopen makes for a long address). http(s) only, no
    // control characters; argv, no shell; off the event loop.
    if (static_cast<TerminalOpcode>(msg.opcode_) == TerminalOpcode::OpenUrl) {
        std::string url;
        if (fd && *fd) {
            struct stat st{};
            if (::fstat(fd->get(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 65536) {
                url.resize(static_cast<size_t>(st.st_size));
                if (::pread(fd->get(), url.data(), url.size(), 0) != static_cast<ssize_t>(url.size())) url.clear();
            }
        } else {
            const char* p = reinterpret_cast<const char*>(msg.payload_);
            url.assign(p, ::strnlen(p, sizeof(msg.payload_)));
        }
        const bool web = url.starts_with("https://") || url.starts_with("http://");
        const bool clean = std::none_of(url.begin(), url.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
        const std::string open = opener();
        if (web && clean && !open.empty())
            aside([open, url] { (void)spawnArgvStatus({open, url}); });
        else
            std::cerr << "[TerminalService] OpenUrl refused\n";
        return true;
    }

    XBusMessage response = msg;
    response.transaction_id_ = msg.transaction_id_;
    const bool code = !client->isTrusted() && peer::isOneOf(client->fd(), {"code"});

    switch (static_cast<TerminalOpcode>(msg.opcode_)) {

    // ── CreateSession ───────────────────────────────────────────────────────
    case TerminalOpcode::CreateSession: {
        TerminalCreateRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.name_[sizeof(req.name_) - 1] = '\0';

        // Code's start in the folder the user gave it: none given, none started.
        const std::string folder = code ? MediaFolderService::codeFolder() : std::string();
        if (code) MediaFolderService::on_code_folder_gone = [] { endCode(); };
        req.command_[sizeof(req.command_) - 1] = '\0';
        // A shell here is the account's own, in no sandbox: for one who administers the
        // computer. (Anybody else's is to be one in a jail, which isn't made yet.)
        const bool allowed = fbx::xserver::administers();
        if (!allowed) std::cerr << "[TerminalService] no shell for an account that isn't in the group wheel\n";
        const uint32_t id = !allowed || (code && folder.empty()) ? 0 : doCreate(req.name_, req.cols_, req.rows_, folder, code ? req.command_ : "");

        TerminalSessionReady ready{};
        ready.id_      = id;
        ready.success_ = id ? 1u : 0u;
        ready.why_     = allowed ? 0 : shared::kTerminalForAdministrators;
        if (id) {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            auto it = sessions_.find(id);
            if (it != sessions_.end()) {
                std::strncpy(ready.name_, it->second.name.c_str(),
                             sizeof(ready.name_) - 1);
                // Auto-attach creating client
                it->second.attached_clients.insert(client);
            }
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &ready, sizeof(ready));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    // ── DestroySession ──────────────────────────────────────────────────────
    case TerminalOpcode::DestroySession: {
        TerminalSessionIdRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        bool theirs = false;
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            theirs = reach(req.session_id_, code) != nullptr;
        }
        if (theirs) doDestroy(req.session_id_);
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        broadcastChanged();
        break;
    }

    // ── ListSessions ────────────────────────────────────────────────────────
    case TerminalOpcode::ListSessions: {
        TerminalSessionIdRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t page = req.session_id_;  // page number reuses session_id field

        std::lock_guard<std::mutex> lock(sessions_mutex_);

        // Collect entries sorted by creation time (ascending)
        std::vector<const Session*> sorted;
        sorted.reserve(sessions_.size());
        for (const auto& [id, s] : sessions_)
            if (s.code == code) sorted.push_back(&s);
        std::sort(sorted.begin(), sorted.end(),
                  [](const Session* a, const Session* b){
                      return a->id < b->id; });       // (two may be of one second)

        constexpr uint32_t kPageSize = 3;
        uint32_t total    = static_cast<uint32_t>(sorted.size());
        uint32_t offset   = page * kPageSize;
        uint32_t count    = 0;

        TerminalListPage lp{};
        lp.page_     = page;
        lp.total_    = total;
        lp.has_more_ = (offset + kPageSize < total) ? 1u : 0u;

        for (uint32_t i = offset; i < total && count < kPageSize; ++i, ++count) {
            const Session* s = sorted[i];
            TerminalSessionEntry& e = lp.entries_[count];
            e.id_          = s->id;
            e.created_     = s->created;
            e.last_active_ = s->last_active;
            e.attached_    = s->attached_clients.empty() ? 0u : 1u;
            std::strncpy(e.name_, s->name.c_str(), sizeof(e.name_) - 1);
        }
        lp.count_ = count;

        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &lp, sizeof(lp));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    // ── AttachSession ───────────────────────────────────────────────────────
    case TerminalOpcode::AttachSession: {
        TerminalSessionIdRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        TerminalSessionReady ready{};
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (Session* s = reach(req.session_id_, code)) {
                s->attached_clients.insert(client);
                ready.id_      = s->id;
                ready.success_ = 1u;
                std::strncpy(ready.name_, s->name.c_str(),
                             sizeof(ready.name_) - 1);
            }
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &ready, sizeof(ready));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    // ── DetachSession ───────────────────────────────────────────────────────
    case TerminalOpcode::DetachSession: {
        TerminalSessionIdRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            auto it = sessions_.find(req.session_id_);
            if (it != sessions_.end())
                it->second.attached_clients.erase(client);
        }
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    // ── RenameSession ───────────────────────────────────────────────────────
    case TerminalOpcode::RenameSession: {
        TerminalRenameRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.name_[sizeof(req.name_) - 1] = '\0';
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (Session* s = reach(req.session_id_, code)) s->name = req.name_;
        }
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        broadcastChanged();
        break;
    }

    // ── ResizeSession ───────────────────────────────────────────────────────
    case TerminalOpcode::ResizeSession: {
        TerminalResizeRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (Session* s = reach(req.session_id_, code); s && s->master_fd >= 0) {
                struct winsize ws{};
                ws.ws_col = req.cols_ ? req.cols_ : 80;
                ws.ws_row = req.rows_ ? req.rows_ : 24;
                ::ioctl(s->master_fd, TIOCSWINSZ, &ws);
                if (s->pid > 0)
                    ::kill(s->pid, SIGWINCH);
            }
        }
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    // ── SendInput ───────────────────────────────────────────────────────────
    case TerminalOpcode::SendInput: {
        TerminalDataChunk chunk{};
        std::memcpy(&chunk, msg.payload_, sizeof(chunk));
        {
            std::lock_guard<std::mutex> lock(sessions_mutex_);
            if (Session* s = reach(chunk.session_id_, code); s && s->master_fd >= 0 &&
                chunk.size_ > 0 && chunk.size_ <= sizeof(chunk.data_)) {
                if (s->typed.size() + chunk.size_ <= kMostTyped) {
                    s->typed.append(reinterpret_cast<const char*>(chunk.data_), chunk.size_);
                    (void)::eventfd_write(s->wake->get(), 1);
                }
                s->last_active =
                    static_cast<uint32_t>(std::time(nullptr));
            }
        }
        // No response for SendInput — fire-and-forget
        break;
    }

    default:
        std::cerr << "[TerminalService] Unknown opcode "
                  << msg.opcode_ << "\n";
        break;
    }

    return true;
}

// ── OnClientDisconnect ────────────────────────────────────────────────────────

void TerminalService::OnClientDisconnect(std::shared_ptr<IpcSocket> client) noexcept {
    std::vector<uint32_t> over;          // Code's that no window shows any more: they end
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (auto& [id, session] : sessions_)
            if (session.attached_clients.erase(client) != 0 && session.code && session.attached_clients.empty()) over.push_back(id);
    }
    for (const uint32_t id : over) doDestroy(id);
}

void TerminalService::endCode() noexcept {
    std::vector<uint32_t> over;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        for (const auto& [id, session] : sessions_)
            if (session.code) over.push_back(id);
    }
    for (const uint32_t id : over) doDestroy(id);
}

} // namespace fbx::xserver
