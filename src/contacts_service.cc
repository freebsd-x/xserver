#include "xserver/contacts_service.h"
#include "shared/app_data.h"
#include "xserver/personal_formats.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <fcntl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace fbx::xserver {

using svc::sendReply;

using namespace shared::personal;
using shared::ContactsOpcode;

std::mutex           ContactsService::mutex_;
std::vector<Contact> ContactsService::items_;
uint32_t             ContactsService::next_id_{1};
std::string          ContactsService::path_;

namespace {

constexpr size_t kMostContact = 2 * kMostDescription + 64 * 1024, kMostFile = 64 * 1024 * 1024;     // (cards can have photos)

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
// A phone number is also found without its spaces and dashes.
std::string digits(std::string_view s) {
    std::string out;
    for (const char c : s) if (c >= '0' && c <= '9') out += c;
    return out;
}

bool matches(const Contact& c, const std::string& words) {
    const auto in = [&](std::string_view s) { return lower(s).find(words) != std::string::npos; };
    if (in(c.first + " " + c.last) || in(c.last + " " + c.first) || in(c.last + c.first) || in(c.organization) || in(c.address)) return true;
    for (const auto& [label, v] : c.emails) if (in(v)) return true;
    const std::string number = digits(words);
    const bool only_number = words.find_first_not_of("0123456789 -+().") == std::string::npos && number.size() > 1;
    for (const auto& [label, v] : c.phones) if (in(v) || (only_number && digits(v).find(number) != std::string::npos)) return true;
    return false;
}

std::string converted(const std::string& text) {
    std::vector<Contact> all;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        const auto f = safestore::oldFields(line);      // id|first|last|email|phone|organization|notes
        if (f.size() < 7) continue;
        Contact c = contactFrom({{"id", f[0]}, {"first", f[1]}, {"last", f[2]}, {"organization", f[5]}, {"notes", f[6]}});
        if (!f[3].empty()) c.emails.emplace_back("Email", f[3]);
        if (!f[4].empty()) c.phones.emplace_back("Phone", f[4]);
        if (c.id) all.push_back(std::move(c));
    }
    return writeAll(all);
}

}  // namespace

void ContactsService::init() noexcept try {
    std::lock_guard lk(mutex_);
    items_.clear();
    next_id_ = 1;
    const std::string path = fbx::shared::appdata::data("com.freebsdx.contacts", "contacts");
    const auto text = safestore::load(path, userfiles::homeDir() + "/.freebsdx-contacts", converted);
    path_ = text ? path : "";
    for (const Fields& f : readRecords(text.value_or(""))) {
        items_.push_back(contactFrom(f));
        next_id_ = std::max(next_id_, items_.back().id + 1);
    }
    for (Contact& c : items_) if (!c.id) c.id = next_id_++;
    LOG_INFO("ContactsService: ready ({} contacts)", items_.size());
} catch (const std::exception& e) {
    LOG_ERROR("Contacts: {}", e.what());
}

std::vector<const Contact*> ContactsService::view(std::string_view words) {
    std::vector<const Contact*> v;
    const std::string w = lower(words);
    for (const Contact& c : items_) if (w.empty() || matches(c, w)) v.push_back(&c);
    std::stable_sort(v.begin(), v.end(), [](const Contact* a, const Contact* b) {
        const auto key = [](const Contact& c) { return c.last.empty() ? std::pair{lower(c.name()), std::string()} : std::pair{lower(c.last), lower(c.first)}; };
        return key(*a) < key(*b);
    });
    return v;
}

uint32_t ContactsService::import(std::string_view card) {
    uint32_t n = 0;
    for (Contact& c : formats::readVcf(card)) {
        const auto sameBut = [&](const Contact& o) {
            Contact x = c;
            x.id = o.id;
            if (x.uid.empty()) x.uid = o.uid;
            return fieldsOf(x) == fieldsOf(o);
        };
        auto it = std::find_if(items_.begin(), items_.end(), [&](const Contact& o) { return (!c.uid.empty() && o.uid == c.uid) || sameBut(o); });
        ++n;
        if (it != items_.end()) {                       // the same one again: not twice
            c.id = it->id;
            if (c.uid.empty()) c.uid = it->uid;
            *it = std::move(c);
            continue;
        }
        c.id = next_id_++;
        items_.push_back(std::move(c));
    }
    return n;
}

void ContactsService::save(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, uint32_t count, uint32_t id) {
    const auto answer = [msg, client, count, id](bool ok) { sendReply(client, msg, shared::ContactsStatusResponse{ok ? 1u : 0u, count, id, {}}, -1, 25); };
    if (path_.empty()) answer(false);
    else safestore::write(path_, writeAll(items_), answer);
    svc::broadcast<char>("com.freebsdx.Contacts", static_cast<uint32_t>(ContactsOpcode::ContactChanged), nullptr);
}

std::vector<Event> ContactsService::birthdays() noexcept {
    std::vector<Event> out;
    std::lock_guard lk(mutex_);
    for (const Contact& c : items_) {
        if (!c.birth_month) continue;
        Event& e = out.emplace_back();
        e.id = c.id;
        e.birthday = true;
        e.all_day = true;
        e.start = e.end = 0;
        e.repeat = Repeat::Yearly;
        // (Without the year: a leap year long ago, for those born on February 29.)
        e.day = dayOf(c.birth_year ? c.birth_year : 1904, c.birth_month, c.birth_day);
        e.title = c.name() + "'s birthday";
    }
    return out;
}

void ContactsService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd) noexcept try {
    const auto op = static_cast<ContactsOpcode>(msg.opcode_);
    const auto status = [&](bool ok, uint32_t count = 0, uint32_t id = 0, int with = -1) {
        sendReply(client, msg, shared::ContactsStatusResponse{ok ? 1u : 0u, count, id, {}}, with);
    };
    std::lock_guard lk(mutex_);
    const auto byId = [&](uint32_t id) { return std::find_if(items_.begin(), items_.end(), [id](const Contact& c) { return c.id == id; }); };
    shared::ContactsIdRequest which{};
    std::memcpy(&which, msg.payload_, sizeof(which));
    const auto entry = [](const Contact& c) {
        shared::ContactEntry e{};
        e.id_ = c.id;
        put(e.first_name_, c.first);
        put(e.last_name_, c.last);
        if (c.first.empty() && c.last.empty()) put(e.first_name_, c.name());
        if (!c.emails.empty()) put(e.email_, c.emails[0].second);
        if (!c.phones.empty()) put(e.phone_, c.phones[0].second);
        put(e.organization_, c.organization);
        put(e.notes_, c.notes);
        return e;
    };

    switch (op) {
    case ContactsOpcode::Add:
    case ContactsOpcode::Update: {
        const auto records = readRecords(fromShared(fd, kMostContact).value_or(""));
        if (records.size() != 1) return status(false);
        Contact c = contactFrom(records[0]);
        if (op == ContactsOpcode::Add) {
            c.id = next_id_++;
            char uid[32];
            std::snprintf(uid, sizeof(uid), "%08x%08x%08x", ::arc4random(), ::arc4random(), ::arc4random());
            c.uid = uid;
            items_.push_back(c);
            return save(msg, client, static_cast<uint32_t>(items_.size()), c.id);
        }
        const auto it = byId(c.id);
        if (it == items_.end()) return status(false);
        c.uid = it->uid;
        c.other = it->other;
        *it = std::move(c);
        return save(msg, client, static_cast<uint32_t>(items_.size()), it->id);
    }
    case ContactsOpcode::Delete: {
        const auto it = byId(which.id_);
        if (it == items_.end()) return status(false, static_cast<uint32_t>(items_.size()));
        items_.erase(it);
        return save(msg, client, static_cast<uint32_t>(items_.size()), which.id_);
    }
    case ContactsOpcode::Get: {
        const auto it = byId(which.id_);
        return it == items_.end() ? status(false) : sendReply(client, msg, entry(*it));
    }
    case ContactsOpcode::List:
    case ContactsOpcode::Search: {
        shared::ContactsSearchRequest req{};            // (a ContactsPageRequest begins the same)
        std::memcpy(&req, msg.payload_, sizeof(req));
        const auto v = view(op == ContactsOpcode::List ? "" : std::string(req.query_, ::strnlen(req.query_, sizeof(req.query_))));
        shared::ContactsListPage page{};
        page.page_ = req.page_;
        page.total_ = static_cast<uint32_t>(v.size());
        if (req.page_ < v.size()) {
            page.valid_ = 1;
            page.has_more_ = req.page_ + 1 < v.size();
            page.entry_ = entry(*v[req.page_]);
        }
        return sendReply(client, msg, page);
    }
    case ContactsOpcode::ListAll: {
        std::vector<Contact> all;
        for (const Contact* c : view("")) all.push_back(*c);
        const UniqueFd with = toShared(writeAll(all));
        return status(with.isValid(), static_cast<uint32_t>(all.size()), 0, with.get());
    }
    case ContactsOpcode::ExportVCard: {
        std::vector<Contact> some;
        for (const Contact* c : view("")) if (!which.id_ || c->id == which.id_) some.push_back(*c);
        const UniqueFd with = toShared(formats::writeVcf(some));
        return status(with.isValid() && !some.empty(), static_cast<uint32_t>(some.size()), which.id_, with.get());
    }
    case ContactsOpcode::ImportVCard: {
        // A file the user picked or dropped comes open; a path only as the app was started with it.
        UniqueFd opened;
        if (fd < 0) {
            shared::ContactsImportRequest req{};
            std::memcpy(&req, msg.payload_, sizeof(req));
            opened = UniqueFd(::open(std::string(req.path_, ::strnlen(req.path_, sizeof(req.path_))).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
            fd = opened.get();
        }
        const uint32_t n = import(fromShared(fd, kMostFile).value_or(""));
        return n ? save(msg, client, n, 0) : status(false);
    }
    default:
        return;
    }
} catch (const std::exception& e) {
    LOG_ERROR("Contacts: {}", e.what());
}

}  // namespace fbx::xserver
