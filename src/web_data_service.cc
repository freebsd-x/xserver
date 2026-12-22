#include "xserver/web_data_service.h"
#include "shared/app_data.h"
#include "xserver/peer_identity.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <optional>
#include <cstring>
#include <ctime>

namespace fbx::xserver {

using svc::sendReply;
using shared::WebDataOpcode;

std::mutex                  WebDataService::mutex_;
std::vector<webdata::Entry> WebDataService::bookmarks_, WebDataService::history_;
std::string                 WebDataService::dir_;

namespace {

uint64_t now() { return static_cast<uint64_t>(std::time(nullptr)); }

// "<url>\n<title>\n" as sent: its two fields.
bool urlAndTitle(int fd, std::string& url, std::string& title) {
    const auto text = fromShared(fd, webdata::kMostUrl + webdata::kMostTitle * 4 + 8);
    if (!text) return false;
    const size_t eol = text->find('\n');
    url = text->substr(0, eol);
    if (eol != std::string::npos) {
        title = text->substr(eol + 1);
        title = title.substr(0, title.find('\n'));
    }
    return webdata::keepable(url);
}

// What's kept in a file: nullopt if it's there but can't be read (nothing saved over it).
std::optional<std::vector<webdata::Entry>> loadFile(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return errno == ENOENT ? std::optional(std::vector<webdata::Entry>{}) : std::nullopt;
    const auto text = userfiles::readFile(path);
    if (!text) return std::nullopt;
    return webdata::read(*text);
}

}  // namespace

void WebDataService::init() noexcept try {
    std::lock_guard lk(mutex_);
    bookmarks_.clear();
    history_.clear();
    dir_.clear();
    const std::string dir = fbx::shared::appdata::data("com.freebsdx.browser", "browser");
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        LOG_ERROR("WebData: {} couldn't be made; nothing will be saved", dir);
        return;
    }
    auto b = loadFile(dir + "/bookmarks"), h = loadFile(dir + "/history");
    if (!b || !h) {
        LOG_ERROR("WebData: {} can't be read; nothing will be saved", dir);
        return;
    }
    bookmarks_ = std::move(*b);
    history_ = std::move(*h);
    if (history_.size() > webdata::kMostHistory) history_.resize(webdata::kMostHistory);
    dir_ = dir;
    LOG_INFO("WebDataService: ready ({} bookmarks, {} pages in history)", bookmarks_.size(), history_.size());
} catch (const std::exception& e) {
    LOG_ERROR("WebData: {}", e.what());
}

void WebDataService::saveBookmarks() {
    if (!dir_.empty()) safestore::write(dir_ + "/bookmarks", webdata::write(bookmarks_));
}
void WebDataService::saveHistory() {
    if (!dir_.empty()) safestore::write(dir_ + "/history", webdata::write(history_));
}
void WebDataService::changed() noexcept {
    svc::broadcast<char>("com.freebsdx.WebData", static_cast<uint32_t>(WebDataOpcode::Changed), nullptr);
}

void WebDataService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd) noexcept try {
    const auto reply = [&](bool ok, uint32_t count = 0, int with = -1) {
        shared::WebDataReply r{};
        r.ok_ = ok ? 1u : 0u;
        r.count_ = count;
        sendReply(client, msg, r, with);
    };
    if (!peer::isOneOf(client->fd(), {"xwebview", "browser"})) {
        LOG_WARN("WebData: DENIED to {}", peer::executable(client->fd()));
        return reply(false);
    }
    shared::WebDataRequest req{};
    std::memcpy(&req, msg.payload_, sizeof(req));
    const std::string query(req.query_, ::strnlen(req.query_, sizeof(req.query_)));
    const size_t limit = req.limit_ ? std::min<size_t>(req.limit_, webdata::kMostHistory) : 50;
    std::lock_guard lk(mutex_);

    switch (static_cast<WebDataOpcode>(msg.opcode_)) {
    case WebDataOpcode::Bookmark: {
        std::string url, title;
        if (!urlAndTitle(fd, url, title)) return reply(false);
        const auto it = std::find_if(bookmarks_.begin(), bookmarks_.end(), [&](const webdata::Entry& e) { return e.url == url; });
        if (req.flags_ & shared::kWebDataAdd) {
            if (it != bookmarks_.end()) {
                if (const std::string t = webdata::clean(title, webdata::kMostTitle); !t.empty()) it->title = t;
            } else {
                if (bookmarks_.size() >= webdata::kMostBookmarks) return reply(false);
                bookmarks_.push_back({url, webdata::clean(title, webdata::kMostTitle), now(), 0});
            }
        } else if (it != bookmarks_.end()) {
            bookmarks_.erase(it);
        }
        saveBookmarks();
        changed();
        return reply(true);
    }
    case WebDataOpcode::Bookmarks: {
        std::string text;
        for (const auto& e : bookmarks_) text += e.url + "\t" + e.title + "\n";
        const UniqueFd with = toShared(text);
        return reply(with.isValid(), static_cast<uint32_t>(bookmarks_.size()), with.get());
    }
    case WebDataOpcode::Visit: {
        std::string url, title;
        if (!urlAndTitle(fd, url, title)) return reply(false);
        webdata::visit(history_, url, title, now());
        saveHistory();
        return reply(true);   // (no broadcast: every page shown would send one)
    }
    case WebDataOpcode::History: {
        std::string text;
        uint32_t n = 0;
        for (const auto& e : history_) {
            if (n >= limit) break;
            if (!query.empty() && !webdata::matches(e, query)) continue;
            text += e.url + "\t" + e.title + "\t" + std::to_string(e.last) + "\t" + std::to_string(e.visits) + "\n";
            ++n;
        }
        const UniqueFd with = toShared(text);
        return reply(with.isValid(), n, with.get());
    }
    case WebDataOpcode::Suggest: {
        std::string text;
        const auto found = webdata::suggest(bookmarks_, history_, query, std::min<size_t>(limit, 12), now());
        for (const auto& s : found) text += std::string(s.bookmark ? "b" : "h") + "\t" + s.url + "\t" + s.title + "\n";
        const UniqueFd with = toShared(text);
        return reply(with.isValid(), static_cast<uint32_t>(found.size()), with.get());
    }
    case WebDataOpcode::Forget: {
        if (fd < 0) {
            history_.clear();
        } else {
            const auto text = fromShared(fd, webdata::kMostUrl + 2);
            if (!text) return reply(false);
            const std::string url = text->substr(0, text->find('\n'));
            std::erase_if(history_, [&](const webdata::Entry& e) { return e.url == url; });
        }
        saveHistory();
        changed();
        return reply(true);
    }
    default:
        return;
    }
} catch (const std::exception& e) {
    LOG_ERROR("WebData: {}", e.what());
}

}  // namespace fbx::xserver
