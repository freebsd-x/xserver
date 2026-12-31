#include "xserver/notes_service.h"
#include "shared/app_data.h"
#include "shared/hangul_names.h"
#include "shared/letter_case.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sstream>

namespace fbx::xserver {

using svc::sendReply;

using namespace shared::personal;
using shared::NotesOpcode;

std::mutex         NotesService::mutex_;
std::vector<Note>  NotesService::items_;
uint32_t           NotesService::next_id_{1};
std::string        NotesService::dir_;

namespace {

constexpr size_t kMostText = kMostNote * 2 + 4096;      // (escaped, a note is longer)

uint32_t now() { return static_cast<uint32_t>(std::time(nullptr)); }
std::string pathOf(const std::string& dir, uint32_t id) { return dir + "/" + std::to_string(id) + ".note"; }

// Where `words` are in `text`, whatever their case; npos if nowhere. Both with whole letters
// (what's pasted from a Mac may be in parts): the place is the one in wholeSyllables(text).
size_t find(std::string_view text, std::string_view words) {
    return shared::lowerCase(shared::wholeSyllables(text)).find(shared::lowerCase(shared::wholeSyllables(words)));     // (as long as they were)
}

// The line of it to show in a list: the one found, else the first with something in it.
std::string lineOf(const std::string& as_written, std::string_view words) {
    const std::string body = shared::wholeSyllables(as_written);
    size_t at = words.empty() ? std::string::npos : find(body, words);
    if (at == std::string::npos) at = body.find_first_not_of(" \t\r\n");
    if (at == std::string::npos) return {};
    size_t begin = body.rfind('\n', at);
    begin = begin == std::string::npos ? 0 : begin + 1;
    if (at - begin > 60) {                              // what was found, not the start of a long line
        begin = at - 40;
        while (begin < at && (static_cast<unsigned char>(body[begin]) & 0xC0) == 0x80) ++begin;
    }
    begin = std::min(body.find_first_not_of(" \t", begin), at);
    return cut(std::string_view(body).substr(begin, std::min(body.find('\n', at), body.size()) - begin), 200);
}

// The notes of the one file there was before.
std::vector<Note> oldNotes(const std::string& text) {
    std::vector<Note> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        const auto f = safestore::oldFields(line);      // id|created|modified|pinned|color|title|body
        if (f.size() < 7) continue;
        Note n = noteFrom({{"id", f[0]}, {"created", f[1]}, {"modified", f[2]}, {"pinned", f[3]}, {"color", f[4]}, {"title", f[5]}, {"body", f[6]}});
        if (n.id) out.push_back(std::move(n));
    }
    return out;
}

}  // namespace

void NotesService::load() {
    namespace fs = std::filesystem;
    const std::string dir = fbx::shared::appdata::data("com.freebsdx.notes", "notes"), old = userfiles::homeDir() + "/.freebsdx-notes";
    std::error_code ec;
    if (!fs::exists(dir, ec) && !ec) {
        // All of them in a folder beside it first: half of them must not look like all.
        const std::string made = dir + ".new";
        fs::remove_all(made, ec);
        bool ok = ::mkdir(made.c_str(), 0700) == 0;
        if (ok && fs::exists(old, ec)) {
            const auto text = userfiles::readFile(old);
            ok = text.has_value();
            if (ok) for (const Note& n : oldNotes(*text)) ok &= userfiles::writeFileAtomic(pathOf(made, n.id), writeAll<Note>({n}), 0600);
        }
        if (!ok || ::rename(made.c_str(), dir.c_str()) != 0) {
            LOG_ERROR("Notes: {} couldn't be made; nothing will be saved", dir);
            return;
        }
    }
    fs::directory_iterator it(dir, ec);
    if (ec) {
        LOG_ERROR("Notes: {} can't be read ({}); nothing will be saved", dir, ec.message());
        return;
    }
    for (const auto& entry : it) {
        if (entry.path().extension() != ".note") continue;
        const auto id = static_cast<uint32_t>(intOr(entry.path().stem().string(), 1, UINT32_MAX - 1, 0));
        if (!id) continue;
        next_id_ = std::max(next_id_, id + 1);          // (also if it can't be read: it isn't written over)
        const auto text = userfiles::readFile(entry.path().string());
        const auto records = readRecords(text.value_or(""));
        if (records.empty()) {
            LOG_ERROR("Notes: {} isn't a note", entry.path().string());
            continue;
        }
        items_.push_back(noteFrom(records[0]));
        items_.back().id = id;
    }
    dir_ = dir;
}

void NotesService::init() noexcept {
    std::lock_guard lk(mutex_);
    items_.clear();
    next_id_ = 1;
    dir_.clear();
    try { load(); } catch (const std::exception& e) { LOG_ERROR("Notes: {}", e.what()); }
    LOG_INFO("NotesService: ready ({} notes)", items_.size());
}

std::vector<const Note*> NotesService::view(std::string_view words) {
    std::vector<const Note*> v;
    for (const Note& n : items_)
        if (words.empty() || find(n.title, words) != std::string::npos || find(n.body, words) != std::string::npos) v.push_back(&n);
    std::stable_sort(v.begin(), v.end(), [](const Note* a, const Note* b) {
        return a->pinned != b->pinned ? a->pinned : a->modified > b->modified;
    });
    return v;
}

void NotesService::changed() noexcept {
    svc::broadcast<char>("com.freebsdx.Notes", static_cast<uint32_t>(NotesOpcode::NoteChanged), nullptr);
}

// Write it, and answer once it's on the disk.
void NotesService::save(const Note& n, const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client) {
    const auto answer = [msg, client, id = n.id](bool ok) { sendReply(client, msg, shared::NotesStatusResponse{ok ? 1u : 0u, id, {}}, -1, 25); };
    if (dir_.empty()) answer(false);
    else safestore::write(pathOf(dir_, n.id), writeAll<Note>({n}), answer);
    changed();
}

void NotesService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd) noexcept try {
    const auto op = static_cast<NotesOpcode>(msg.opcode_);
    const auto status = [&](bool ok, uint32_t id = 0, int with = -1) { sendReply(client, msg, shared::NotesStatusResponse{ok ? 1u : 0u, id, {}}, with); };
    std::lock_guard lk(mutex_);
    const auto byId = [&](uint32_t id) { return std::find_if(items_.begin(), items_.end(), [id](const Note& n) { return n.id == id; }); };
    shared::NotesIdRequest which{};
    std::memcpy(&which, msg.payload_, sizeof(which));

    switch (op) {
    case NotesOpcode::Add:
    case NotesOpcode::Update: {
        const auto text = fromShared(fd, kMostText);
        const auto records = readRecords(text.value_or(""));
        if (records.size() != 1) return status(false);
        Note n = noteFrom(records[0]);
        if (op == NotesOpcode::Add) {
            n.id = next_id_++;
            n.created = n.modified = now();
            items_.push_back(std::move(n));
            return save(items_.back(), msg, client);
        }
        const auto it = byId(n.id);
        if (it == items_.end()) return status(false);
        n.created = it->created;
        n.modified = now();
        n.other = it->other;
        *it = std::move(n);
        return save(*it, msg, client);
    }
    case NotesOpcode::Pin:
    case NotesOpcode::Unpin: {
        const auto it = byId(which.id_);
        if (it == items_.end()) return status(false);
        it->pinned = op == NotesOpcode::Pin;
        return save(*it, msg, client);
    }
    case NotesOpcode::Delete: {
        const auto it = byId(which.id_);
        if (it == items_.end()) return status(false);
        items_.erase(it);
        const auto answer = [msg, client, id = which.id_](bool ok) { sendReply(client, msg, shared::NotesStatusResponse{ok ? 1u : 0u, id, {}}, -1, 25); };
        if (dir_.empty()) answer(false);
        else safestore::remove(pathOf(dir_, which.id_), answer);
        return changed();
    }
    case NotesOpcode::Get: {
        const auto it = byId(which.id_);
        if (it == items_.end()) return status(false);
        const UniqueFd with = toShared(writeAll<Note>({*it}));
        return status(with.isValid(), it->id, with.get());
    }
    case NotesOpcode::ListAll: {
        shared::NotesSearchRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const std::string words(req.query_, ::strnlen(req.query_, sizeof(req.query_)));
        std::vector<Note> some;
        for (const Note* n : view(words)) {
            Note& s = some.emplace_back();
            s.id = n->id;
            s.created = n->created;
            s.modified = n->modified;
            s.pinned = n->pinned;
            s.color = n->color;
            s.title = n->title;
            s.body = lineOf(n->body, words);
        }
        const UniqueFd with = toShared(writeAll(some));
        return status(with.isValid(), static_cast<uint32_t>(some.size()), with.get());
    }
    case NotesOpcode::List:
    case NotesOpcode::Search: {
        shared::NotesSearchRequest req{};               // (a NotesPageRequest begins the same)
        std::memcpy(&req, msg.payload_, sizeof(req));
        const auto v = view(op == NotesOpcode::List ? "" : std::string(req.query_, ::strnlen(req.query_, sizeof(req.query_))));
        shared::NotesListPage page{};
        page.page_ = req.page_;
        page.total_ = static_cast<uint32_t>(v.size());
        if (req.page_ < v.size()) {
            const Note& n = *v[req.page_];
            page.count_ = 1;
            page.has_more_ = req.page_ + 1 < v.size();
            page.entry_.id_ = n.id;
            page.entry_.created_ = n.created;
            page.entry_.modified_ = n.modified;
            page.entry_.pinned_ = n.pinned;
            page.entry_.color_ = n.color;
            put(page.entry_.title_, n.title);
            put(page.entry_.body_, n.body);
        }
        return sendReply(client, msg, page);
    }
    default:
        return;
    }
} catch (const std::exception& e) {
    LOG_ERROR("Notes: {}", e.what());
}

}  // namespace fbx::xserver
