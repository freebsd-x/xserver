#include "xserver/default_apps_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/mime_service.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"
#include "shared/personal_data.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace fbx::xserver {

namespace {

using namespace svc;

struct Category {
    const char*              name;
    std::vector<std::string> mimes;   // the first one represents the category
};

const std::vector<Category>& categories() {
    static const std::vector<Category> kAll = {
        {"Web Browser",  {"text/html"}},
        {"Text Editor",  {"text/plain", "text/markdown"}},
        {"Image Viewer", {"image/png", "image/jpeg", "image/gif", "image/webp", "image/svg+xml", "image/bmp", "image/tiff", "image/avif"}},
        {"Music",        {"audio/mpeg", "audio/flac", "audio/wav", "audio/ogg",
                          "audio/mp4", "audio/opus", "audio/aac", "audio/aiff", "audio/x-ms-wma", "audio/x-ape", "audio/x-wavpack", "audio/x-musepack", "audio/x-tta", "audio/x-matroska"}},
        {"Video",        {"video/mp4", "video/x-matroska", "video/webm",
                          "video/quicktime", "video/x-msvideo", "video/mpeg", "video/mp2t", "video/ogg", "video/3gpp", "video/x-flv", "video/x-ms-wmv"}},
        {"PDF Viewer",   {"application/pdf"}},
        {"Archives",     {"application/zip", "application/x-tar", "application/gzip",
                          "application/x-7z-compressed", "application/vnd.rar", "application/x-bzip2", "application/x-xz", "application/zstd", "application/x-cpio", "application/x-iso9660-image", "application/vnd.ms-cab-compressed", "application/java-archive"}},
    };
    return kAll;
}

// Categories some installed app handles.
std::vector<const Category*> available() {
    std::vector<const Category*> out;
    for (const auto& c : categories())
        if (!MimeService::allHandlers(c.mimes.front()).empty()) out.push_back(&c);
    return out;
}

std::string label(const std::string& app_id) {
    std::string n = MimeService::appName(app_id);
    return n.empty() ? app_id : n;
}

}  // namespace

bool DefaultAppsService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                        const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.DefaultApps") != 0) return false;
    using Op = shared::DefaultAppsOpcode;
    constexpr const char* kName = "com.freebsdx.DefaultApps";
    switch (static_cast<Op>(msg.opcode_)) {
    case Op::ListDefaults: {
        auto cats = available();
        uint32_t page = readPage(msg);
        shared::DefaultAppPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(cats.size());
        if (page < cats.size()) {
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < cats.size() ? 1u : 0u;
            std::strncpy(pg.category_, cats[page]->name, sizeof(pg.category_) - 1);
            std::string h = label(MimeService::defaultHandler(cats[page]->mimes.front()));
            std::strncpy(pg.handler_, h.c_str(), sizeof(pg.handler_) - 1);
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case Op::CycleDefault: {
        shared::DefaultAppRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.category_[sizeof(req.category_) - 1] = '\0';
        bool ok = false;
        for (const Category* c : available()) {
            if (std::strcmp(c->name, req.category_) != 0) continue;
            // Stable order (by name) so cycling visits every handler.
            auto handlers = MimeService::allHandlers(c->mimes.front());
            std::sort(handlers.begin(), handlers.end(),
                      [](const std::string& a, const std::string& b) { return label(a) < label(b); });
            std::string cur = MimeService::defaultHandler(c->mimes.front());
            auto it = std::find(handlers.begin(), handlers.end(), cur);
            size_t next = it == handlers.end() ? 0 : (static_cast<size_t>(it - handlers.begin()) + 1) % handlers.size();
            for (const auto& mime : c->mimes) MimeService::setDefault(mime, handlers[next]);
            LOG_INFO("DefaultAppsService: {} → {}", c->name, label(handlers[next]));
            ok = true;
            break;
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(Op::DefaultsChanged), nullptr);
        break;
    }
    case Op::ListChoices: {
        shared::DefaultAppChoice r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r.category_[sizeof(r.category_) - 1] = '\0';
        r.total_ = r.chosen_ = 0;
        std::memset(r.app_id_, 0, sizeof(r.app_id_));
        std::memset(r.name_, 0, sizeof(r.name_));
        for (const Category* c : available()) {
            if (std::strcmp(c->name, r.category_) != 0) continue;
            auto handlers = MimeService::allHandlers(c->mimes.front());
            std::sort(handlers.begin(), handlers.end(), [](const std::string& a, const std::string& b) { return label(a) < label(b); });
            r.total_ = static_cast<uint32_t>(handlers.size());
            if (r.index_ >= handlers.size()) break;
            std::strncpy(r.app_id_, handlers[r.index_].c_str(), sizeof(r.app_id_) - 1);
            shared::personal::put(r.name_, label(handlers[r.index_]));
            r.chosen_ = handlers[r.index_] == MimeService::defaultHandler(c->mimes.front()) ? 1u : 0u;
        }
        reply(msg, client, kName, msg.opcode_, &r);
        break;
    }
    case Op::SetDefault: {
        shared::DefaultAppChoice r{};
        std::memcpy(&r, msg.payload_, sizeof(r));
        r.category_[sizeof(r.category_) - 1] = r.app_id_[sizeof(r.app_id_) - 1] = '\0';
        uint32_t ok = 0;
        for (const Category* c : available())
            if (std::strcmp(c->name, r.category_) == 0)
                for (const auto& mime : c->mimes) ok |= MimeService::setDefault(mime, r.app_id_) ? 1u : 0u;
        shared::DefaultAppChoice done{};
        std::memcpy(&done, &ok, sizeof(ok));
        reply(msg, client, kName, msg.opcode_, &done);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(Op::DefaultsChanged), nullptr);
        break;
    }
    default: break;
    }
    return true;
}

} // namespace fbx::xserver
