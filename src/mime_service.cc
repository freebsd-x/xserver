#include "xserver/mini_json.h"
#include "xserver/mime_service.h"
#include <mutex>
#include <thread>
#include "xserver/ipc_socket.h"
#include "xserver/config_service.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <cstring>

namespace fbx::xserver {

// ─── Extension → MIME type table ─────────────────────────────────────────────

static constexpr std::pair<std::string_view, std::string_view> kExtMime[] = {
    {".txt",   "text/plain"},
    {".md",    "text/markdown"},
    {".markdown","text/markdown"},
    {".html",  "text/html"},
    {".htm",   "text/html"},
    {".css",   "text/css"},
    {".js",    "text/javascript"},
    {".mjs",   "text/javascript"},
    {".json",  "application/json"},
    {".xml",   "application/xml"},
    {".svg",   "image/svg+xml"},
    {".png",   "image/png"},
    {".jpg",   "image/jpeg"},
    {".jpeg",  "image/jpeg"},
    {".jpe",   "image/jpeg"},
    {".bmp",   "image/bmp"},
    {".tif",   "image/tiff"},
    {".tiff",  "image/tiff"},
    {".avif",  "image/avif"},
    {".gif",   "image/gif"},
    {".webp",  "image/webp"},
    {".ico",   "image/x-icon"},
    {".pdf",   "application/pdf"},
    {".sh",    "application/x-sh"},
    {".bash",  "application/x-sh"},
    {".zsh",   "application/x-sh"},
    {".cc",    "text/x-c++"},
    {".cpp",   "text/x-c++"},
    {".cxx",   "text/x-c++"},
    {".hpp",   "text/x-c++"},
    {".hh",    "text/x-c++"},
    {".c",     "text/x-c"},
    {".h",     "text/x-c"},
    {".py",    "text/x-python"},
    {".rs",    "text/x-rust"},
    {".go",    "text/x-go"},
    {".java",  "text/x-java-source"},
    {".rb",    "text/x-ruby"},
    {".ts",    "text/typescript"},
    {".toml",  "application/toml"},
    {".yaml",  "application/yaml"},
    {".yml",   "application/yaml"},
    {".zip",   "application/zip"},
    {".tar",   "application/x-tar"},
    {".gz",    "application/gzip"},
    {".bz2",   "application/x-bzip2"},
    {".xz",    "application/x-xz"},
    {".tgz",   "application/gzip"},
    {".tbz2",  "application/x-bzip2"},
    {".txz",   "application/x-xz"},
    {".zst",   "application/zstd"},
    {".7z",    "application/x-7z-compressed"},
    {".rar",   "application/vnd.rar"},
    {".cpio",  "application/x-cpio"},
    {".iso",   "application/x-iso9660-image"},
    {".cab",   "application/vnd.ms-cab-compressed"},
    {".jar",   "application/java-archive"},
    {".xpkg",  "application/x-xpkg"},         // an app: Settings shows what it is, and installs it
    {".mp3",   "audio/mpeg"},
    {".m4a",   "audio/mp4"},
    {".opus",  "audio/opus"},
    {".oga",   "audio/ogg"},
    {".aac",   "audio/aac"},
    {".aif",   "audio/aiff"},
    {".aiff",  "audio/aiff"},
    {".wma",   "audio/x-ms-wma"},
    {".ape",   "audio/x-ape"},
    {".wv",    "audio/x-wavpack"},
    {".mpc",   "audio/x-musepack"},
    {".tta",   "audio/x-tta"},
    {".mka",   "audio/x-matroska"},
    {".ogg",   "audio/ogg"},
    {".wav",   "audio/wav"},
    {".flac",  "audio/flac"},
    {".mp4",   "video/mp4"},
    {".mkv",   "video/x-matroska"},
    {".webm",  "video/webm"},
    {".m4v",   "video/mp4"},
    {".mov",   "video/quicktime"},
    {".avi",   "video/x-msvideo"},
    {".mpg",   "video/mpeg"},
    {".mpeg",  "video/mpeg"},
    {".m2ts",  "video/mp2t"},                 // (.ts is TypeScript here)
    {".ogv",   "video/ogg"},
    {".3gp",   "video/3gpp"},
    {".flv",   "video/x-flv"},
    {".wmv",   "video/x-ms-wmv"},
    {".ics",   "text/calendar"},
    {".vcf",   "text/vcard"},
    {".eml",   "message/rfc822"},
    {".log",   "text/plain"},
    {".text",  "text/plain"},
    {".conf",  "text/plain"},
    {".cfg",   "text/plain"},
    {".ini",   "text/plain"},
    {".diff",  "text/plain"},
    {".patch", "text/plain"},
    {".srt",   "text/plain"},
    {".vtt",   "text/plain"},
    {".csv",   "text/csv"},
    {".tsv",   "text/tab-separated-values"},
    {".tex",   "text/x-tex"},
    {".lua",   "text/x-lua"},
    {".pl",    "text/x-perl"},
    {".php",   "text/x-php"},
    {".sql",   "text/x-sql"},
    {".swift", "text/x-swift"},
    {".kt",    "text/x-kotlin"},
    {".cmake", "text/x-cmake"},
    {".jsx",   "text/javascript"},
    {".tsx",   "text/typescript"},
};

// JSON scanning of manifests / the catalog: xserver/mini_json.h.

// Text, whatever it's text of: what opens plain text can open it.
static bool isText(std::string_view mime) {
    return mime.starts_with("text/") || mime == "application/json" || mime == "application/xml" || mime == "application/toml" ||
           mime == "application/yaml" || mime == "application/x-sh";
}

static std::string_view preferred(std::string_view mime) {
    if (mime == "text/calendar") return "com.freebsdx.calendar";
    if (mime == "text/vcard") return "com.freebsdx.contacts";
    if (mime == "message/rfc822") return "com.freebsdx.mail";
    if (mime == "text/html" || mime == "application/xhtml+xml") return "com.freebsdx.browser";
    if (mime == "application/pdf") return "com.freebsdx.pdfviewer";
    if (mime.starts_with("image/")) return "com.freebsdx.imageviewer";
    if (mime.starts_with("audio/")) return "com.freebsdx.musicplayer";
    if (mime.starts_with("video/")) return "com.freebsdx.videoplayer";
    if (isText(mime)) return "com.freebsdx.texteditor";
    return {};
}

// ─── MimeService::loadFromAppsDir ────────────────────────────────────────────

namespace {
// The thread that reads them, joined at the program's end should nothing have asked.
// (A plain thread with its own ending: FreeBSD 15.1's libc++ has no std::jthread.)
struct Loading {
    std::thread thread;
    ~Loading() { if (thread.joinable()) thread.join(); }
};
Loading    g_loading;
std::mutex g_loading_mutex;
}

void MimeService::loadInBackground(std::vector<std::string> apps_dirs) noexcept {
    settle();
    std::lock_guard<std::mutex> lk(g_loading_mutex);
    try {
        g_loading.thread = std::thread([apps_dirs] { for (const std::string& d : apps_dirs) load(d); });
    } catch (...) {
        for (const std::string& d : apps_dirs) load(d);     // (no thread to be had: now, then)
    }
}

void MimeService::settle() noexcept {
    std::lock_guard<std::mutex> lk(g_loading_mutex);
    if (g_loading.thread.joinable() && g_loading.thread.get_id() != std::this_thread::get_id()) g_loading.thread.join();
}

void MimeService::loadFromAppsDir(const std::string& apps_dir) noexcept {
    settle();
    load(apps_dir);
}

void MimeService::load(const std::string& apps_dir) noexcept {
    try {
        if (!std::filesystem::exists(apps_dir)) return;
        for (const auto& entry : std::filesystem::directory_iterator(apps_dir)) {
            if (!entry.is_directory() || entry.path().extension() != ".xapp") continue;
            auto manifest = entry.path() / "manifest.json";
            if (!std::filesystem::exists(manifest)) continue;

            std::ifstream f(manifest);
            std::string content((std::istreambuf_iterator<char>(f)), {});

            std::string id   = mini_json::value(content, "identifier");
            std::string name = mini_json::value(content, "name");
            auto types       = mini_json::array(content, "mime_types");

            if (const std::string program = std::filesystem::path(mini_json::value(content, "executable")).filename(); !program.empty() && !name.empty())
                programs_[program] = name;
            if (id.empty() || types.empty()) continue;

            app_names_[id] = name;
            for (const auto& mime : types) {
                // Apply any user override stored via SetDefaultHandler
                auto& handlers = registry_[mime];
                // Avoid duplicates
                bool exists = std::any_of(handlers.begin(), handlers.end(),
                    [&id](const AppEntry& e){ return e.app_id == id; });
                if (!exists)
                    handlers.push_back({id, name});
            }
            std::cout << "[MimeService] Registered " << name
                      << " (" << id << ") for " << types.size() << " type(s)\n";
        }
    } catch (const std::exception& ex) {
        std::cerr << "[MimeService] loadFromAppsDir error: " << ex.what() << "\n";
    }

    // What opens plain text comes last for every other kind of text (.yaml, .csv, .java:
    // Files said that no app could open them).
    if (const auto plain = registry_.find("text/plain"); plain != registry_.end()) {
        const std::vector<AppEntry> openers = plain->second;
        for (const auto& [ext, type] : kExtMime) {
            if (!isText(type)) continue;
            auto& handlers = registry_[std::string(type)];
            for (const auto& o : openers)
                if (std::none_of(handlers.begin(), handlers.end(), [&](const AppEntry& e) { return e.app_id == o.app_id; })) handlers.push_back(o);
        }
    }

    // With nothing chosen by the user, the app made for the kind comes first: which one was
    // first depended on the order of the folders on the disk.
    for (auto& [mime, handlers] : registry_) {
        const std::string_view first = preferred(mime);
        const auto it = std::find_if(handlers.begin(), handlers.end(), [first](const AppEntry& e) { return e.app_id == first; });
        if (it != handlers.end()) std::rotate(handlers.begin(), it, it + 1);
    }

    // Apply persisted user overrides: config key "mime.default.<mime>" = app_id
    // Promote the stored app to the front of each affected handler list.
    for (auto& [mime, handlers] : registry_) {
        std::string override_key = "mime.default." + mime;
        std::string stored = ConfigService::get(override_key);
        if (stored.empty()) continue;
        auto it = std::find_if(handlers.begin(), handlers.end(),
            [&stored](const AppEntry& e){ return e.app_id == stored; });
        if (it != handlers.end() && it != handlers.begin())
            std::rotate(handlers.begin(), it, it + 1); // move to front
    }
}

// ─── Public queries ───────────────────────────────────────────────────────────

std::string MimeService::mimeFromExtension(std::string_view ext) noexcept {
    // Normalise to lower-case for comparison
    std::string low(ext);
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    for (const auto& [e, m] : kExtMime) {
        if (e == low) return std::string(m);
    }
    return "application/octet-stream";
}

std::string MimeService::mimeFromName(const std::string& path) noexcept {
    const std::filesystem::path p(path);
    const std::string ext = p.extension().string();
    if (!ext.empty()) return mimeFromExtension(ext);
    // No ending: the settings files (.zshrc), and those that are always text.
    const std::string name = p.filename().string();
    if (name.size() > 1 && name.front() == '.' && name != "..") return "text/plain";
    for (const char* known : {"README", "LICENSE", "LICENCE", "COPYING", "COPYRIGHT", "AUTHORS", "CHANGELOG", "CHANGES", "NEWS", "TODO", "INSTALL",
                              "Makefile", "makefile", "GNUmakefile", "Dockerfile", "UPDATING"})
        if (name == known) return "text/plain";
    return "application/octet-stream";
}

void MimeService::forget(const std::string& app_id) noexcept {
    settle();
    for (auto& [mime, handlers] : registry_) std::erase_if(handlers, [&](const AppEntry& e) { return e.app_id == app_id; });
    app_names_.erase(app_id);
}

std::string MimeService::defaultHandler(const std::string& mime_type) noexcept {
    settle();
    auto it = registry_.find(mime_type);
    if (it == registry_.end() || it->second.empty()) return "";
    return it->second.front().app_id;
}

std::vector<std::string> MimeService::allHandlers(const std::string& mime_type) noexcept {
    settle();
    std::vector<std::string> ids;
    auto it = registry_.find(mime_type);
    if (it == registry_.end()) return ids;
    for (const auto& e : it->second) ids.push_back(e.app_id);
    return ids;
}

// ─── XBus message handler ─────────────────────────────────────────────────────

void MimeService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                  const shared::XBusMessage& msg) noexcept {
    settle();
    using namespace shared;
    XBusMessage resp = msg;

    switch (static_cast<MimeOpcode>(msg.opcode_)) {

    case MimeOpcode::QueryHandler: {
        MimeQueryRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        std::string mime;
        if (req.is_path_) {
            mime = mimeFromName(std::string(req.path_, strnlen(req.path_, sizeof(req.path_))));
        } else {
            mime = std::string(req.path_, strnlen(req.path_, sizeof(req.path_)));
        }

        MimeHandlerList list{};
        list.page_     = 0;
        list.has_more_ = 0;

        auto it = registry_.find(mime);
        if (it != registry_.end() && !it->second.empty()) {
            const AppEntry& best = it->second.front();
            list.count_ = 1;
            list.total_ = static_cast<uint32_t>(it->second.size());
            std::strncpy(list.handler_.app_id_,   best.app_id.c_str(),  sizeof(list.handler_.app_id_)   - 1);
            std::strncpy(list.handler_.app_name_,  best.app_name.c_str(), sizeof(list.handler_.app_name_) - 1);
            std::strncpy(list.handler_.mime_type_, mime.c_str(),          sizeof(list.handler_.mime_type_) - 1);
            list.handler_.is_default_ = 1;
        }

        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &list, sizeof(list));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});

        if (list.count_ == 0)
            std::cout << "[MimeService] QueryHandler: no handler for " << mime << "\n";
        else
            std::cout << "[MimeService] QueryHandler: " << mime
                      << " → " << list.handler_.app_id_ << "\n";
        break;
    }

    case MimeOpcode::SetDefaultHandler: {
        MimeSetDefaultRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::string mime(req.mime_type_, strnlen(req.mime_type_, sizeof(req.mime_type_)));
        std::string app_id(req.app_id_, strnlen(req.app_id_, sizeof(req.app_id_)));

        setDefault(mime, app_id);
        break;
    }

    case MimeOpcode::HandlerAt: {
        MimeHandlerAt req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const std::string what(req.path_, strnlen(req.path_, sizeof(req.path_)));
        const std::string mime = req.is_path_ ? mimeFromName(what) : what;
        MimeHandlerList page{};
        const auto it = registry_.find(mime);
        if (it != registry_.end() && req.index_ < it->second.size()) {
            const auto& handlers = it->second;
            page.count_ = 1;
            page.total_ = static_cast<uint32_t>(handlers.size());
            page.page_ = req.index_;
            page.has_more_ = req.index_ + 1 < handlers.size() ? 1 : 0;
            std::strncpy(page.handler_.app_id_, handlers[req.index_].app_id.c_str(), sizeof(page.handler_.app_id_) - 1);
            std::strncpy(page.handler_.app_name_, handlers[req.index_].app_name.c_str(), sizeof(page.handler_.app_name_) - 1);
            std::strncpy(page.handler_.mime_type_, mime.c_str(), sizeof(page.handler_.mime_type_) - 1);
            page.handler_.is_default_ = req.index_ == 0 ? 1 : 0;
        } else if (it != registry_.end()) {
            page.total_ = static_cast<uint32_t>(it->second.size());
        }
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &page, sizeof(page));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case MimeOpcode::ListHandlers: {
        MimeQueryRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        std::string mime;
        if (req.is_path_) {
            mime = mimeFromName(std::string(req.path_, strnlen(req.path_, sizeof(req.path_))));
        } else {
            mime = std::string(req.path_, strnlen(req.path_, sizeof(req.path_)));
        }

        // Return handlers one page at a time (one per message)
        // For simplicity, send all handlers sequentially — clients reassemble
        auto it = registry_.find(mime);
        if (it == registry_.end() || it->second.empty()) {
            MimeHandlerList empty{};
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &empty, sizeof(empty));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }

        const auto& handlers = it->second;
        uint32_t total = static_cast<uint32_t>(handlers.size());
        for (uint32_t i = 0; i < total; ++i) {
            MimeHandlerList page{};
            page.count_    = 1;
            page.total_    = total;
            page.page_     = i;
            page.has_more_ = (i + 1 < total) ? 1 : 0;
            std::strncpy(page.handler_.app_id_,    handlers[i].app_id.c_str(),   sizeof(page.handler_.app_id_)   - 1);
            std::strncpy(page.handler_.app_name_,   handlers[i].app_name.c_str(),  sizeof(page.handler_.app_name_) - 1);
            std::strncpy(page.handler_.mime_type_,  mime.c_str(),                  sizeof(page.handler_.mime_type_) - 1);
            page.handler_.is_default_ = (i == 0) ? 1 : 0;
            std::memset(resp.payload_, 0, sizeof(resp.payload_));
            std::memcpy(resp.payload_, &page, sizeof(page));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        }
        break;
    }

    default:
        std::cerr << "[MimeService] Unknown opcode 0x" << std::hex << msg.opcode_
                  << std::dec << "\n";
        break;
    }
}

bool MimeService::setDefault(const std::string& mime, const std::string& app_id) noexcept {
    settle();
    // Promote app_id to the front of the handler list
    auto it = registry_.find(mime);
    if (it == registry_.end()) return false;
    auto eit = std::find_if(it->second.begin(), it->second.end(),
        [&app_id](const AppEntry& e){ return e.app_id == app_id; });
    if (eit == it->second.end()) return false;
    if (eit != it->second.begin()) std::rotate(it->second.begin(), eit, eit + 1);

    // Persist the override
    ConfigService::set("mime.default." + mime, app_id);
    std::cout << "[MimeService] SetDefault: " << mime << " → " << app_id << "\n";
    return true;
}

std::string MimeService::appName(const std::string& app_id) noexcept {
    settle();
    auto it = app_names_.find(app_id);
    return it == app_names_.end() ? std::string{} : it->second;
}

std::string MimeService::nameOfProgram(const std::string& program) noexcept {
    settle();
    auto it = programs_.find(program);
    if (it == programs_.end() && program.ends_with("_app")) it = programs_.find(program.substr(0, program.size() - 4));
    return it == programs_.end() ? std::string{} : it->second;
}

} // namespace fbx::xserver
