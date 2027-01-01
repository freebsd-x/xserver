#include "xserver/aside.h"
#include "xserver/files_service.h"
#include "xserver/archive_ops.h"
#include "xserver/file_ops.h"
#include "xserver/media_ops.h"
#include "xserver/pkgupdates_service.h"
#include "xserver/net_shares.h"
#include "xserver/nearby.h"
#include "xserver/firewall_service.h"
#include "xserver/ipc_socket.h"
#include "shared/logger.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fbx::xserver {

namespace {

using shared::FilesOpcode;
using shared::FilesVerb;
constexpr const char* kName = "com.freebsdx.Files";
constexpr size_t kMostText = 8u << 20;       // of what's asked: some 100,000 names
constexpr int kMostAtOnce = 8;               // lists and the like, of all windows

struct Job {
    uint32_t id = 0;
    std::weak_ptr<IpcSocket> client;
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::condition_variable cv;
    std::optional<fileops::Choice> answer;
    bool for_all = false;
    std::atomic<bool> asking{false};         // its question waits for an answer
};

std::mutex g_mu;
std::map<uint32_t, std::shared_ptr<Job>> g_jobs;
uint32_t g_next = 1;
int g_small = 0;                             // requests being answered
FilesVerb g_held_verb{};
std::vector<std::string> g_held;
// What's being dragged, of any Files window or the desktop: the one it's dropped on asks.
std::vector<std::string> g_drag;
bool g_drag_changeable = false;
std::chrono::steady_clock::time_point g_drag_since{};

// The last thing each window did, for it to undo. Gone with its connection.
std::map<std::weak_ptr<IpcSocket>, std::vector<fileops::Change>, std::owner_less<>> g_undo;

void remember(const std::shared_ptr<IpcSocket>& client, std::vector<fileops::Change> changes) {
    std::lock_guard lk(g_mu);
    std::erase_if(g_undo, [](const auto& u) { return u.first.expired(); });
    if (!client) return;
    if (changes.empty()) g_undo.erase(client);
    else g_undo[client] = std::move(changes);
}

template <size_t N>
void putText(char (&to)[N], const std::string& s) {
    size_t n = std::min(s.size(), N - 1);
    while (n < s.size() && n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // not inside a letter
    std::memcpy(to, s.data(), n);
}

void send(const std::shared_ptr<IpcSocket>& to, uint32_t transaction, uint32_t opcode, const void* payload, int fd = -1, bool surely = true) {
    shared::XBusMessage m{};
    m.transaction_id_ = transaction;
    m.opcode_ = opcode;
    std::strncpy(m.service_name_, kName, sizeof(m.service_name_) - 1);
    std::memcpy(m.payload_, payload, sizeof(m.payload_));
    // (Sending never waits; with its window busy there may be no room just now.)
    for (int tries = 0; tries < 250; ++tries) {
        const auto sent = to->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, fd);
        if (sent || !surely || (sent.error().value() != EAGAIN && sent.error().value() != EWOULDBLOCK && sent.error().value() != ENOBUFS)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void reply(const std::shared_ptr<IpcSocket>& to, const shared::XBusMessage& msg, int error, const std::string& text = {}, uint32_t count = 0,
           uint32_t job = 0, int fd = -1, bool surely = true) {
    shared::FilesReply r{};
    r.error_ = error;
    r.count_ = count;
    r.job_ = job;
    putText(r.text_, error ? fileops::errorText(error) : text);
    send(to, msg.transaction_id_, msg.opcode_, &r, fd, surely);
}

// It didn't work, in words of its own.
void replyWhy(const std::shared_ptr<IpcSocket>& to, const shared::XBusMessage& msg, int error, const std::string& why) {
    shared::FilesReply r{};
    r.error_ = error;
    putText(r.text_, why.empty() ? fileops::errorText(error) : why);
    send(to, msg.transaction_id_, msg.opcode_, &r, -1, true);
}

// The pieces of text in the shared memory that came along. (pread: a pipe, which could
// keep the desktop waiting, is refused.)
std::optional<std::vector<std::string>> textOf(int fd) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMostText) return std::nullopt;
    std::string all(static_cast<size_t>(st.st_size), '\0');
    for (size_t at = 0; at < all.size();) {
        const ssize_t n = ::pread(fd, all.data() + at, all.size() - at, static_cast<off_t>(at));
        if (n <= 0) return std::nullopt;
        at += static_cast<size_t>(n);
    }
    std::vector<std::string> out;
    for (size_t at = 0; at < all.size();) {
        const size_t end = all.find('\0', at);
        if (end == std::string::npos) return std::nullopt;       // cut short
        out.push_back(all.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

UniqueFd memory(const std::string& bytes) {
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd.isValid() || ::ftruncate(fd.get(), static_cast<off_t>(bytes.size())) != 0) return {};
    for (size_t at = 0; at < bytes.size();) {
        const ssize_t n = ::pwrite(fd.get(), bytes.data() + at, bytes.size() - at, static_cast<off_t>(at));
        if (n <= 0) return {};
        at += static_cast<size_t>(n);
    }
    return fd;
}

void replyWith(const std::shared_ptr<IpcSocket>& to, const shared::XBusMessage& msg, const std::string& bytes, uint32_t count, uint32_t job = 0) {
    const UniqueFd fd = memory(bytes);
    reply(to, msg, fd.isValid() ? 0 : ENOMEM, {}, count, job, fd.get());
}

// A request answered by itself: a list, a rename.
void small(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, const std::vector<std::string>& text) {
    const auto op = static_cast<FilesOpcode>(msg.opcode_);
    if (op == FilesOpcode::Places) {
        std::string out;
        uint32_t n = 0;
        for (const auto& d : fileops::drives()) {
            for (const std::string& s : {d.name, d.path, std::string(d.writable ? "1" : "0")}) out.append(s.c_str(), s.size() + 1);
            ++n;
        }
        replyWith(client, msg, out, n);
        return;
    }
    if (op == FilesOpcode::Shares) {
        std::string out;
        const auto all = netshares::list();
        for (const auto& s : all)
            for (const std::string& t : {s.name(), s.path, s.computer, s.folder, s.user, std::string(s.kept ? "1" : "")}) out.append(t.c_str(), t.size() + 1);
        replyWith(client, msg, out, static_cast<uint32_t>(all.size()));
        return;
    }
    if (op == FilesOpcode::ShareOpen || op == FilesOpcode::ShareClose || op == FilesOpcode::ShareForget) {
        std::string path;
        int e = EINVAL;
        if (op == FilesOpcode::ShareOpen && (text.size() == 4 || text.size() == 6 || text.size() == 7)) {
            mediaops::Share s{text[0], text[1], text[2], text[3]};
            netshares::Password how;
            if (text.size() == 7) s.address = text[6];
            if (text.size() >= 6) how = {text[4] == "kept", text[4] == "keep", text[5]};
            e = netshares::open(s, path, how);
            ::explicit_bzero(s.password.data(), s.password.size());
            ::explicit_bzero(how.keychain.data(), how.keychain.size());
        } else if (op == FilesOpcode::ShareClose && text.size() == 1) e = netshares::close(text[0]);
        else if (op == FilesOpcode::ShareForget && text.size() == 2) e = netshares::forget(text[0], text[1]);
        else if (op == FilesOpcode::ShareForget && text.size() == 3 && text[2] == "password") e = netshares::forgetPassword(text[0], text[1]);
        shared::FilesReply r{};
        r.error_ = e;
        putText(r.text_, !e || e == shared::kShareMoved ? path : op == FilesOpcode::ShareOpen ? netshares::openText(e) : fileops::errorText(e));
        if (!e && path.size() >= sizeof(r.text_)) r.text_[0] = '\0';   // (never half a path: it's in the list)
        send(client, msg.transaction_id_, msg.opcode_, &r);
        return;
    }
    if (op == FilesOpcode::ShareFolders) {
        if (text.size() != 4) { reply(client, msg, EINVAL); return; }
        mediaops::Share s{text[0], "", text[1], text[2]};
        s.address = text[3];
        std::vector<std::string> names;
        const int e = netshares::folders(s, names);
        ::explicit_bzero(s.password.data(), s.password.size());
        if (e) { replyWhy(client, msg, e, netshares::foldersText(e)); return; }
        std::string out;
        for (const auto& n : names) out.append(n.c_str(), n.size() + 1);
        const UniqueFd fd = memory(out);
        reply(client, msg, fd.isValid() ? 0 : ENOMEM, s.address, static_cast<uint32_t>(names.size()), 0, fd.get());
        return;
    }
    if (op == FilesOpcode::Nearby) {
        if (text.size() != 1 || (text[0] != "bonjour" && text[0] != "windows")) { reply(client, msg, EINVAL); return; }
        // (Not so many at once that a folder couldn't be listed meanwhile.)
        static std::atomic<int> looking{0};
        struct One { bool good = ++looking <= 4; ~One() { --looking; } } one;
        if (!one.good) { reply(client, msg, EBUSY); return; }
        const auto all = nearby::look(text[0] == "bonjour" ? nearby::Way::Bonjour : nearby::Way::Windows);
        std::string out;
        for (const auto& f : all)
            for (const std::string& t : {f.shown, f.computer, f.address}) out.append(t.c_str(), t.size() + 1);
        const auto test = nearby::test();
        const bool wall = all.empty() && (test.on ? test.firewall : FirewallService::on());
        replyWith(client, msg, out, static_cast<uint32_t>(all.size()), wall ? 1 : 0);
        return;
    }
    if (op == FilesOpcode::ShareHelper) {
        std::string why;
        const int e = text.size() == 1 && (text[0] == "install" || text[0] == "wait") ? shareHelper(text[0] == "install", why) : EINVAL;
        if (e) replyWhy(client, msg, e, why);
        else reply(client, msg, 0);
        return;
    }
    // A phone, a camera or a share (media_ops.h): not on disk.
    if (op != FilesOpcode::ListTrash && !text.empty() && mediaops::owns(text[0])) {
        switch (op) {
        case FilesOpcode::List: {
            shared::FilesList want{};
            std::memcpy(&want, msg.payload_, sizeof(want));
            std::vector<fileops::Entry> entries;
            if (const int e = mediaops::list(text[0], entries, want.hidden_ != 0)) { reply(client, msg, e); return; }
            std::string out;
            for (const auto& x : entries) {
                shared::FilesEntry rec{};
                rec.size_ = x.size;
                rec.mtime_ = x.mtime;
                rec.kind_ = static_cast<uint8_t>(x.kind);
                out.append(reinterpret_cast<const char*>(&rec), sizeof(rec));
                for (const std::string* t : {&x.name, &x.path, &x.origin}) out.append(t->c_str(), t->size() + 1);
            }
            replyWith(client, msg, out, static_cast<uint32_t>(entries.size()));
            return;
        }
        case FilesOpcode::NewFolder: {
            if (text.size() != 2) { reply(client, msg, EINVAL); return; }
            std::string name = text[1];
            reply(client, msg, mediaops::makeFolder(text[0], name), name);
            return;
        }
        case FilesOpcode::Picture: {
            std::string bytes;
            if (const int e = mediaops::readPicture(text[0], bytes)) { reply(client, msg, e); return; }
            replyWith(client, msg, bytes, static_cast<uint32_t>(bytes.size()));
            return;
        }
        case FilesOpcode::Fetch: {
            std::string local, kept;
            if (const int e = mediaops::fetch(text[0], local, kept)) { reply(client, msg, e); return; }
            replyWith(client, msg, std::string(local.c_str(), local.size() + 1) + std::string(kept.c_str(), kept.size() + 1), 2);
            return;
        }
        default: {                                               // (renamed, a new file, an archive: not on one)
            shared::FilesReply r{};
            r.error_ = ENOTSUP;
            putText(r.text_, netshares::owns(text[0]) ? "That can't be done in a shared folder. Copy it here, and do it here."
                                                      : "That can't be done on a phone or camera. Copy it here, and do it here.");
            send(client, msg.transaction_id_, msg.opcode_, &r);
            return;
        }
        }
    }
    if (op == FilesOpcode::Fetch) { reply(client, msg, ENOENT); return; }
    const fileops::Areas areas = fileops::usersAreas();
    if (op == FilesOpcode::NewFile) {
        if (text.size() != 2) { reply(client, msg, EINVAL); return; }
        std::string name = text[1];
        reply(client, msg, fileops::makeFile(areas, text[0], name), name);
        return;
    }
    if (op == FilesOpcode::Picture) {
        if (text.size() != 1) { reply(client, msg, EINVAL); return; }
        std::string bytes;
        if (const int e = fileops::readPicture(areas, text[0], bytes)) { reply(client, msg, e); return; }
        replyWith(client, msg, bytes, static_cast<uint32_t>(bytes.size()));
        return;
    }
    if (op == FilesOpcode::Rename || op == FilesOpcode::NewFolder) {
        if (text.size() != 2) { reply(client, msg, EINVAL); return; }
        std::string name = text[1];
        std::vector<fileops::Change> done;
        const int e = op == FilesOpcode::Rename ? fileops::rename(areas, text[0], name, &done) : fileops::makeFolder(areas, text[0], name, &done);
        if (!done.empty()) remember(client, std::move(done));
        reply(client, msg, e, name);
        return;
    }
    if (op == FilesOpcode::ArchiveList) {
        if (text.size() != 2) { reply(client, msg, EINVAL); return; }
        std::vector<archiveops::Entry> in;
        if (const int e = archiveops::list(areas, text[0], text[1], in)) {
            shared::FilesReply r{};
            r.error_ = e;
            putText(r.text_, archiveops::errorText(e));
            send(client, msg.transaction_id_, msg.opcode_, &r);
            return;
        }
        std::string out;
        for (const auto& x : in) {
            shared::FilesEntry rec{};
            rec.size_ = x.size;
            rec.mtime_ = x.mtime;
            rec.kind_ = static_cast<uint8_t>(x.kind);
            rec.link_ = x.link ? 1 : 0;
            rec.locked_ = x.encrypted ? 1 : 0;
            out.append(reinterpret_cast<const char*>(&rec), sizeof(rec));
            out.append(x.path.c_str(), x.path.size() + 1);
            out.append(2, '\0');
        }
        replyWith(client, msg, out, static_cast<uint32_t>(in.size()));
        return;
    }
    std::vector<fileops::Entry> entries;
    if (op == FilesOpcode::List && text.size() != 1) { reply(client, msg, EINVAL); return; }
    shared::FilesList want{};
    std::memcpy(&want, msg.payload_, sizeof(want));
    const int e = op == FilesOpcode::List ? fileops::list(areas, text[0], entries, want.hidden_ != 0) : fileops::listTrash(areas, entries);
    // Not one of its places, or one this account may not read: they are told apart.
    if (e == EACCES && op == FilesOpcode::List && !areas.covers(text[0])) {
        replyWhy(client, msg, e, "Files can look in your home folder, /tmp, snapshots and drives.");
        return;
    }
    if (e) { reply(client, msg, e); return; }
    std::string out;
    for (const auto& x : entries) {
        shared::FilesEntry rec{};
        rec.size_ = x.size;
        rec.mtime_ = x.mtime;
        rec.kind_ = static_cast<uint8_t>(x.kind);
        rec.link_ = x.link ? 1 : 0;
        out.append(reinterpret_cast<const char*>(&rec), sizeof(rec));
        for (const std::string* s : {&x.name, &x.path, &x.origin}) out.append(s->c_str(), s->size() + 1);
    }
    replyWith(client, msg, out, static_cast<uint32_t>(entries.size()));
}

void tell(const Job& job, const shared::FilesEvent& ev, bool surely) {
    if (const auto client = job.client.lock()) send(client, 0, static_cast<uint32_t>(FilesOpcode::Event), &ev, -1, surely);
}

void run(const std::shared_ptr<Job>& job, FilesVerb verb, std::vector<std::string> text) {
    fileops::Hooks hooks;
    hooks.stop = &job->stop;
    fileops::Progress at;
    auto last = std::chrono::steady_clock::time_point{};
    hooks.progress = [&](const fileops::Progress& p) {
        const auto now = std::chrono::steady_clock::now();
        at = p;
        if (now - last < std::chrono::milliseconds(150)) return;
        last = now;
        shared::FilesEvent ev{job->id, shared::FilesEventKind::Progress, p.bytes, p.total, p.item, p.items, 0, 0, 0, {}};
        putText(ev.text_, p.name);
        tell(*job, ev, false);
    };
    std::optional<fileops::Choice> always;
    hooks.ask = [&](const std::string& name, bool folder) {
        if (always) return *always;
        {
            std::lock_guard lk(job->mu);
            job->answer.reset();
        }
        shared::FilesEvent ev{job->id, shared::FilesEventKind::Question, at.bytes, at.total, at.item, at.items, folder ? 1u : 0u, 0, 0, {}};
        putText(ev.text_, name);
        tell(*job, ev, true);
        std::unique_lock lk(job->mu);
        job->asking = true;
        job->cv.wait(lk, [&] { return job->answer.has_value() || job->stop.load(); });
        job->asking = false;
        const auto choice = job->stop.load() ? fileops::Choice::Stop : *job->answer;
        if (job->for_all) always = choice;
        return choice;
    };

    const fileops::Areas areas = fileops::usersAreas();
    fileops::Outcome o;
    std::string to;
    if (verb == FilesVerb::Copy || verb == FilesVerb::Move) {
        to = text.front();
        text.erase(text.begin());
    }
    const bool archive = verb == FilesVerb::Pack || verb == FilesVerb::Unpack;
    std::vector<fileops::Change> changes;
    auto what = fileops::Change::What::Renamed;
    if (verb == FilesVerb::Undo) {
        std::lock_guard lk(g_mu);
        if (const auto it = g_undo.find(job->client); it != g_undo.end()) changes = std::move(it->second);
        if (!changes.empty()) what = changes.back().what;
    }
    // On a phone or camera, or to one (media_ops.h).
    const bool media = verb != FilesVerb::Undo && verb != FilesVerb::Empty && (mediaops::anyOwned(text) || (!to.empty() && mediaops::owns(to)));
    if (media) {
        if (verb == FilesVerb::Copy || verb == FilesVerb::Move) o = mediaops::copy(areas, text, to, hooks, verb == FilesVerb::Move);
        else if (verb == FilesVerb::Trash || verb == FilesVerb::Erase) o = mediaops::remove(text, hooks);
        else { o.failed = static_cast<uint32_t>(text.size()); o.error = ENOTSUP; o.failed_name = text.empty() ? "" : text[0].substr(text[0].rfind('/') + 1); }
    } else switch (verb) {
        case FilesVerb::Undo:    o = fileops::undo(areas, changes, hooks); break;
        case FilesVerb::Copy:    o = fileops::copy(areas, text, to, hooks); break;
        case FilesVerb::Move:    o = fileops::move(areas, text, to, hooks); break;
        case FilesVerb::Trash:   o = fileops::trash(areas, text, hooks); break;
        case FilesVerb::Restore: o = fileops::restore(areas, text, hooks); break;
        case FilesVerb::Empty:   o = fileops::emptyTrash(areas, hooks, text.empty() ? nullptr : &text); break;
        case FilesVerb::Erase:   o = fileops::erase(areas, text, hooks); break;
        case FilesVerb::Pack:    o = archiveops::pack(areas, text.at(0), {text.begin() + 1, text.end()}, hooks); break;
        case FilesVerb::Unpack:  o = archiveops::unpack(areas, text.at(0), text.at(1), text.at(2), {text.begin() + 3, text.end()}, hooks); break;
    }
    LOG_INFO("Files: job {} (verb {}): {} done, {} skipped, {} failed{}", job->id, static_cast<uint32_t>(verb), o.done, o.skipped, o.failed,
             o.stopped ? ", stopped" : "");
    if (verb != FilesVerb::Undo) changes = std::move(o.changes);
    // (A job that did nothing leaves what could be undone before it.)
    if (verb == FilesVerb::Undo || o.done || !changes.empty()) remember(job->client.lock(), std::move(changes));
    bool undoable = false;
    if (verb == FilesVerb::Move && o.done) {                     // what was cut isn't there to paste again
        std::lock_guard lk(g_mu);
        if (g_held_verb == FilesVerb::Move) { g_held.clear(); g_held_verb = {}; }
    }
    {
        std::lock_guard lk(g_mu);                                // the next may start once it's heard
        g_jobs.erase(job->id);
        undoable = g_undo.contains(job->client);
    }
    shared::FilesEvent ev{job->id, shared::FilesEventKind::Done, at.bytes, at.total, at.item, at.items, undoable ? 1u : 0u, o.failed, o.error, {}};
    putText(ev.text_, media && (verb == FilesVerb::Trash || verb == FilesVerb::Erase) ? mediaops::sayRemoved(o) : archive ? archiveops::say(verb == FilesVerb::Pack, o) : verb == FilesVerb::Undo ? fileops::sayUndone(what, o) : fileops::say(static_cast<fileops::Verb>(verb), o));
    tell(*job, ev, true);
}

}  // namespace

void FilesService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd) noexcept {
    if (!client) return;
    try {
        const auto op = static_cast<FilesOpcode>(msg.opcode_);
        auto refuse = [&](int e) { reply(client, msg, e, {}, 0, 0, -1, false); };
        switch (op) {
        case FilesOpcode::Answer:
        case FilesOpcode::Cancel: {
            shared::FilesAnswer a{};
            std::memcpy(&a, msg.payload_, sizeof(a));
            std::shared_ptr<Job> job;
            {
                std::lock_guard lk(g_mu);
                if (const auto it = g_jobs.find(a.job_); it != g_jobs.end() && it->second->client.lock() == client) job = it->second;
            }
            if (!job || (op == FilesOpcode::Answer && (a.choice_ < 1 || a.choice_ > 4))) { refuse(ENOENT); return; }
            {
                std::lock_guard lk(job->mu);
                if (op == FilesOpcode::Cancel) job->stop = true;
                else { job->answer = static_cast<fileops::Choice>(a.choice_); job->for_all = a.for_all_ != 0; }
            }
            job->cv.notify_all();
            refuse(0);
            return;
        }
        case FilesOpcode::Drag: {
            auto got = textOf(fd);
            shared::FilesDrag d{};
            std::memcpy(&d, msg.payload_, sizeof(d));
            {
                std::lock_guard lk(g_mu);
                g_drag = got ? std::move(*got) : std::vector<std::string>{};
                g_drag_changeable = d.changeable_ != 0;
                g_drag_since = std::chrono::steady_clock::now();
            }
            refuse(got ? 0 : EINVAL);
            return;
        }
        case FilesOpcode::Dragged: {
            const auto got = textOf(fd);
            std::string out;
            uint32_t n = 0, move = 0;
            {
                std::lock_guard lk(g_mu);
                if (got && got->size() == 1 && !g_drag.empty() && g_drag[0] == (*got)[0] &&
                    std::chrono::steady_clock::now() - g_drag_since < std::chrono::minutes(1)) {
                    for (const auto& s : g_drag) out.append(s.c_str(), s.size() + 1);
                    n = static_cast<uint32_t>(g_drag.size());
                    move = g_drag_changeable ? 1 : 0;
                    g_drag.clear();                 // (one drop)
                }
            }
            replyWith(client, msg, out, n, move);
            return;
        }
        case FilesOpcode::Held: {
            std::string out;
            uint32_t n = 0, verb = 0;
            {
                std::lock_guard lk(g_mu);
                for (const auto& s : g_held) out.append(s.c_str(), s.size() + 1);
                n = static_cast<uint32_t>(g_held.size());
                verb = static_cast<uint32_t>(g_held_verb);
            }
            replyWith(client, msg, out, n, verb);
            return;
        }
        case FilesOpcode::List: case FilesOpcode::ListTrash: case FilesOpcode::Places:
        case FilesOpcode::Rename: case FilesOpcode::NewFolder: case FilesOpcode::Start: case FilesOpcode::Hold: case FilesOpcode::ArchiveList:
        case FilesOpcode::NewFile: case FilesOpcode::Picture: case FilesOpcode::Fetch:
        case FilesOpcode::Shares: case FilesOpcode::ShareOpen: case FilesOpcode::ShareClose: case FilesOpcode::ShareForget:
        case FilesOpcode::ShareHelper: case FilesOpcode::Nearby: case FilesOpcode::ShareFolders: break;
        default: refuse(EINVAL); return;
        }

        std::vector<std::string> text;
        shared::FilesJob want{};
        std::memcpy(&want, msg.payload_, sizeof(want));
        const bool job_like = op == FilesOpcode::Start || op == FilesOpcode::Hold;
        const bool wordless = op == FilesOpcode::ListTrash || op == FilesOpcode::Places || op == FilesOpcode::Shares ||
                              (op == FilesOpcode::Start && (want.verb_ == FilesVerb::Empty || want.verb_ == FilesVerb::Undo));
        // (Emptying the Trash: what the person was asked about, if that came along.)
        if (!wordless || (op == FilesOpcode::Start && want.verb_ == FilesVerb::Empty && fd >= 0)) {
            auto got = textOf(fd);
            if (!got) { refuse(EINVAL); return; }
            text = std::move(*got);
        }
        if (job_like) {
            const auto v = static_cast<uint32_t>(want.verb_);
            const bool places = want.verb_ == FilesVerb::Copy || want.verb_ == FilesVerb::Move;
            const size_t least = want.verb_ == FilesVerb::Unpack ? 3 : places || want.verb_ == FilesVerb::Pack ? 2 : 1;
            if (v < 1 || v > 9 || (op == FilesOpcode::Hold && !places) || (!wordless && text.size() < (op == FilesOpcode::Start ? least : 1u))) {
                refuse(EINVAL);
                return;
            }
        }
        if (op == FilesOpcode::Hold) {
            {
                std::lock_guard lk(g_mu);
                g_held_verb = want.verb_;
                g_held = std::move(text);
            }
            refuse(0);
            return;
        }
        if (op == FilesOpcode::Start) {
            auto job = std::make_shared<Job>();
            job->client = client;
            {
                std::lock_guard lk(g_mu);
                for (const auto& [id, j] : g_jobs)
                    if (j->client.lock() == client) { job.reset(); break; }
                if (job) g_jobs[job->id = g_next++] = job;
            }
            if (!job) { refuse(EBUSY); return; }
            try {
                aside([job, client, msg, verb = want.verb_, text = std::move(text)]() mutable {
                    reply(client, msg, 0, {}, 0, job->id);       // (before anything it has to tell)
                    client.reset();
                    try { run(job, verb, std::move(text)); }
                    catch (...) { std::lock_guard lk(g_mu); g_jobs.erase(job->id); }
                });
            } catch (...) {
                std::lock_guard lk(g_mu);
                g_jobs.erase(job->id);
            }
            return;
        }
        {
            std::lock_guard lk(g_mu);
            if (g_small >= kMostAtOnce) { refuse(EBUSY); return; }
            ++g_small;
        }
        try {
            aside([client, msg, text = std::move(text)]() mutable {
                try { small(client, msg, text); } catch (...) {}
                if (const auto op = static_cast<FilesOpcode>(msg.opcode_); op == FilesOpcode::ShareOpen || op == FilesOpcode::ShareFolders)
                    for (auto& t : text) ::explicit_bzero(t.data(), t.size());   // (a password's among them)
                std::lock_guard lk(g_mu);
                --g_small;
            });
        } catch (...) {
            std::lock_guard lk(g_mu);
            --g_small;
        }
    } catch (...) {}
}

void FilesService::onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept {
    std::lock_guard lk(g_mu);
    g_undo.erase(client);
    for (const auto& [id, job] : g_jobs) {
        if (job->client.lock() != client) continue;
        { std::lock_guard jl(job->mu); job->stop = true; }
        job->cv.notify_all();
    }
}

bool FilesService::busy() noexcept {
    std::lock_guard lk(g_mu);
    return !g_jobs.empty();
}

std::shared_ptr<IpcSocket> FilesService::asking() noexcept {
    std::lock_guard lk(g_mu);
    for (const auto& [id, job] : g_jobs)
        if (job->asking.load()) if (auto c = job->client.lock()) return c;
    return nullptr;
}

void FilesService::stopAll() noexcept {
    for (int tries = 0; tries < 100; ++tries) {
        {
            std::lock_guard lk(g_mu);
            if (g_jobs.empty()) return;
            for (const auto& [id, job] : g_jobs) {
                { std::lock_guard jl(job->mu); job->stop = true; }
                job->cv.notify_all();
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

}  // namespace fbx::xserver
