// font_manager_service.cc — com.freebsdx.FontManager XBus service
//
// Enumerates installed fonts via fc-list, installs fonts by copying to
// ~/.fonts + running fc-cache, and removes user-installed fonts.
// All font data is cached after the first enumeration; install/remove
// invalidate the cache and broadcast FontsChanged to all clients.

#include "xserver/aside.h"
#include "xserver/wire_string.h"
#include "xserver/font_files.h"
#include "xserver/font_manager_service.h"

#include <cstdio>
#include <fstream>
#include <shared/desktop_font.h>
#include "shared/personal_data.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/async_shell.h"

#include <iostream>
#include <sstream>
#include <algorithm>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <filesystem>
#include <unistd.h>
#include <sys/stat.h>

namespace fbx {

namespace fs = std::filesystem;

std::mutex                    FontManagerService::mutex_;
std::vector<shared::FontInfo> FontManagerService::cache_;
bool                          FontManagerService::cache_ready_ = false;

// ── isValidFontPath ───────────────────────────────────────────────────────────
// A whole path, to a kind of file that's a font. Any name will do (no shell sees it, and
// "나눔고딕.ttf" was turned down), but one that would break fc-list's lines.

bool FontManagerService::isValidFontPath(const std::string& path) noexcept {
    if (path.empty() || path[0] != '/' || path.size() > 255) return false;
    if (std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 0x20 || c == 0x7F; })) return false;
    return detectFormat(path) != "?";
}

// ── isUserFont ────────────────────────────────────────────────────────────────

bool FontManagerService::isUserFont(const std::string& path) noexcept try {
    const char* home = std::getenv("HOME");
    if (!home) return false;
    // (Where it really is: "~/.fonts/../x.ttf" isn't in it.)
    std::error_code ec, ec2;
    const fs::path in = fs::canonical(fs::path(path).parent_path(), ec), ours = fs::canonical(std::string(home) + "/.fonts", ec2);
    if (ec || ec2) return false;
    const std::string at = in.string() + "/", base = ours.string() + "/";
    return at.rfind(base, 0) == 0;
} catch (...) { return false; }

// ── detectFormat ─────────────────────────────────────────────────────────────

std::string FontManagerService::detectFormat(const std::string& path) noexcept {
    auto ext_pos = path.rfind('.');
    if (ext_pos == std::string::npos) return "?";
    std::string ext = path.substr(ext_pos + 1);
    // lower-case
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == "ttf")  return "TTF";
    if (ext == "otf")  return "OTF";
    if (ext == "ttc")  return "TTC";
    if (ext == "pfa" || ext == "pfb") return "Type1";
    if (ext == "bdf")  return "BDF";
    if (ext == "pcf" || xserver::fontfiles::packedPcf(path)) return "PCF";
    if (ext == "woff") return "WOFF";
    if (ext == "woff2") return "WOFF2";
    return "?";
}

using xserver::fontfiles::kBetween;

// ── enumerateFonts ────────────────────────────────────────────────────────────
// Runs fc-list and parses its lines: family, style, file.

std::vector<shared::FontInfo> FontManagerService::enumerateFonts() noexcept {
    std::vector<shared::FontInfo> result;

    // fc-list --format is available on fontconfig ≥ 2.9 (FreeBSD ports default).
    // Bounded so a stuck fontconfig scan can't hang the event loop.
    const char* home = std::getenv("HOME");
    std::string user_prefix = home ? (std::string(home) + "/.fonts/") : "";

    // argv, no shell; sorted and de-duplicated here rather than by `| sort -u`.
    std::istringstream raw(xserver::runCapped(
        {"fc-list", "--format", std::string("%{family[0]}") + kBetween + "%{style[0]}" + kBetween + "%{file}\n"}));
    std::vector<std::string> lines;
    for (std::string l; std::getline(raw, l);) lines.push_back(std::move(l));
    std::sort(lines.begin(), lines.end());
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    for (std::string line : lines) {
        // strip trailing newline
        if (!line.empty() && line.back() == '\n') line.pop_back();
        if (line.empty()) continue;

        auto p1 = line.find(kBetween);
        if (p1 == std::string::npos) continue;
        auto p2 = line.find(kBetween, p1 + 1);
        if (p2 == std::string::npos) continue;

        std::string family = line.substr(0, p1);
        std::string style  = line.substr(p1 + 1, p2 - p1 - 1);
        std::string path   = line.substr(p2 + 1);

        // family may be "DejaVu Sans,DejaVu Sans Condensed" — take part before first comma
        auto comma = family.find(',');
        if (comma != std::string::npos) family = family.substr(0, comma);
        // same for style
        comma = style.find(',');
        if (comma != std::string::npos) style = style.substr(0, comma);

        // Trim leading/trailing spaces
        auto trim = [](std::string& s) {
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))  s.pop_back();
        };
        trim(family); trim(style); trim(path);

        if (family.empty() || path.empty()) continue;

        shared::FontInfo fi{};
        shared::personal::put(fi.family_, family);
        shared::personal::put(fi.style_, style);
        shared::personal::put(fi.path_, path);
        std::string fmt = detectFormat(path);
        std::strncpy(fi.format_, fmt.c_str(),    sizeof(fi.format_) - 1);
        fi.is_user_installed_ = (!user_prefix.empty() && path.rfind(user_prefix, 0) == 0) ? 1u : 0u;

        result.push_back(fi);
    }
    return result;
}

// ── installFont ───────────────────────────────────────────────────────────────

bool FontManagerService::installFont(const std::string& src_path) noexcept {
    if (!isValidFontPath(src_path)) return false;

    const char* home = std::getenv("HOME");
    if (!home) return false;

    // Ensure ~/.fonts exists
    std::string fonts_dir = std::string(home) + "/.fonts";
    std::error_code ec;
    fs::create_directories(fonts_dir, ec);

    // Extract filename
    std::string fname = src_path.substr(src_path.rfind('/') + 1);
    if (fname.empty()) return false;

    if (!fs::is_regular_file(src_path, ec)) return false;       // (a pipe would never end)
    static std::mutex one;                                      // (two of one name, asked for at once)
    std::lock_guard<std::mutex> lk(one);
    // (By what the files say they are: the same family and style is the same font.)
    const auto is = [](const std::string& file) {
        return xserver::runCapped({"fc-scan", "--format", std::string("%{family[0]}") + kBetween + "%{style[0]}\n", file});
    };
    const std::string ours = is(src_path);
    if (ours.empty()) return false;                             // no font, whatever it's called
    const std::string dest = xserver::fontfiles::placeFor(fonts_dir, fname, [&](const std::string& there) {
        std::error_code no;
        return fs::equivalent(src_path, there, no) || is(there) == ours;
    });

    // Validate dest path
    if (!isValidFontPath(dest)) return false;
    if (fs::equivalent(src_path, dest, ec)) return true;        // (it's there already)

    // Beside it and then in its place: written over, it changed under the apps that have it open.
    const std::string tmp = dest + ".new";
    std::error_code gone;
    fs::copy_file(src_path, tmp, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(tmp, fs::perms(0644), ec);
    if (!ec) fs::rename(tmp, dest, ec);
    if (ec) {
        std::cerr << "[FontManager] copy failed: " << ec.message() << "\n";
        fs::remove(tmp, gone);
        return false;
    }

    // Rebuild font cache for user fonts (non-blocking, quick)
    (void)fbx::xserver::spawnArgvRun({"fc-cache", "-f", fonts_dir}, 60);

    return true;
}

// ── removeFont ────────────────────────────────────────────────────────────────

bool FontManagerService::removeFont(const std::string& asked) noexcept {
    std::string path = asked;
    std::error_code ec;
    // (A path too long for the list came from it cut short.)
    if (const char* home = std::getenv("HOME"); home && !fs::exists(fs::symlink_status(path, ec)))
        path = xserver::fontfiles::wholePath(std::string(home) + "/.fonts", asked, [](const std::string& s) {
            return shared::personal::cut(s, sizeof(shared::FontInfo::path_) - 1);
        });
    if (!isValidFontPath(path)) return false;
    if (!isUserFont(path)) {
        std::cerr << "[FontManager] removeFont denied: not a user font: " << path << "\n";
        return false;
    }

    if (!fs::remove(path, ec) || ec) {
        std::cerr << "[FontManager] remove failed: " << (ec ? ec.message() : "it isn't there") << "\n";
        return false;
    }

    const char* home = std::getenv("HOME");
    if (home) {
        (void)fbx::xserver::spawnArgvRun({"fc-cache", "-f", std::string(home) + "/.fonts"}, 60);
    }

    return true;
}

// ── sendStatus ────────────────────────────────────────────────────────────────

static void sendStatus(std::shared_ptr<fbx::IpcSocket> client,
                       const shared::XBusMessage& req,
                       bool ok, const std::string& msg) noexcept {
    shared::XBusMessage resp = req;
    shared::FontStatusResponse st{};
    st.success_ = ok ? 1u : 0u;
    std::strncpy(st.message_, msg.c_str(), sizeof(st.message_) - 1);
    std::memcpy(resp.payload_, &st, sizeof(st));
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
}

// ── saveDesktopFont ───────────────────────────────────────────────────────────

// The desktop's font, kept in the desktop folder (shared/desktop_font.h): written whole
// beside it, then put in its place, so an app starting meanwhile reads the old or the new.
bool FontManagerService::saveDesktopFont(shared::desktopfont::Font font, shared::desktopfont::Style style) noexcept {
    try {
        const std::string to = shared::appdata::desktop(shared::desktopfont::kName);
        const std::string tmp = to + ".new";
        {
            std::ofstream f(tmp, std::ios::trunc);
            f << shared::desktopfont::line(font, style) << "\n";
            f.close();                                   // (only now is it known: a full disk left it empty)
            if (!f) { std::remove(tmp.c_str()); return false; }
        }
        if (std::rename(tmp.c_str(), to.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
        return true;
    } catch (...) {
        return false;
    }
}

// ── broadcastFontsChanged ─────────────────────────────────────────────────────

static void broadcastFontsChanged() noexcept {
    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.FontManager",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::FontManagerOpcode::FontsChanged);
    xserver::BroadcastXBusMessage(msg);
}

// ── init ──────────────────────────────────────────────────────────────────────

void FontManagerService::init() noexcept {
    // Pre-warm the font cache on a background thread so the first ListFonts
    // request is served from memory.
    xserver::aside([]() {
        try {
            auto fonts = enumerateFonts();
            std::lock_guard<std::mutex> lk(mutex_);
            cache_       = std::move(fonts);
            cache_ready_ = true;
            std::cout << "[FontManager] cached " << cache_.size() << " fonts\n";
        } catch (...) {
            std::lock_guard<std::mutex> lk(mutex_);
            cache_ready_ = true; // mark ready so callers don't spin-wait
            std::cerr << "[FontManager] cache warm-up failed\n";
        }
    });
}

// ── handleMessage ─────────────────────────────────────────────────────────────

void FontManagerService::handleMessage(const shared::XBusMessage& msg,
                                       std::shared_ptr<IpcSocket> client) noexcept {
    const auto op = static_cast<shared::FontManagerOpcode>(msg.opcode_);

    switch (op) {

    case shared::FontManagerOpcode::ListFonts: {
        shared::FontPageRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        uint32_t page = req.page_;

        std::vector<shared::FontInfo> snapshot;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!cache_ready_) {
                // Cache not ready — re-enumerate synchronously
                cache_      = enumerateFonts();
                cache_ready_ = true;
            }
            snapshot = cache_;
        }

        if (page >= snapshot.size()) {
            // Past end — send empty terminal page
            shared::FontListPage pg{};
            pg.page_     = page;
            pg.has_more_ = 0;
            pg.total_    = static_cast<uint32_t>(snapshot.size());
            pg.count_    = 0;
            shared::XBusMessage resp = msg;
            std::memcpy(resp.payload_, &pg, sizeof(pg));
            (void)client->sendSurely(
                {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
            break;
        }

        shared::FontListPage pg{};
        pg.page_     = page;
        pg.has_more_ = (page + 1 < snapshot.size()) ? 1u : 0u;
        pg.total_    = static_cast<uint32_t>(snapshot.size());
        pg.count_    = 1;
        pg.font_     = snapshot[page];

        shared::XBusMessage resp = msg;
        std::memcpy(resp.payload_, &pg, sizeof(pg));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case shared::FontManagerOpcode::InstallFont: {
        shared::FontInstallRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        std::string path = xserver::wireString(req.path_);

        // Run async so we can ack immediately
        xserver::aside([path, msg, client]() {
            try {
                bool ok = installFont(path);
                if (ok) {
                    auto fresh = enumerateFonts();
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        cache_ = std::move(fresh);
                    }
                    broadcastFontsChanged();
                }
                sendStatus(client, msg, ok,
                           ok ? "Font installed." : "Install failed.");
            } catch (...) {
                sendStatus(client, msg, false, "Internal error");
            }
        });
        break;
    }

    case shared::FontManagerOpcode::RemoveFont: {
        shared::FontRemoveRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        std::string path = xserver::wireString(req.path_);

        xserver::aside([path, msg, client]() {
            try {
                bool ok = removeFont(path);
                if (ok) {
                    auto fresh = enumerateFonts();
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        cache_ = std::move(fresh);
                    }
                    broadcastFontsChanged();
                }
                sendStatus(client, msg, ok,
                           ok ? "Font removed." : "Remove failed (system fonts cannot be removed).");
            } catch (...) {
                sendStatus(client, msg, false, "Internal error");
            }
        });
        break;
    }

    case shared::FontManagerOpcode::GetDesktopFont: {
        shared::DesktopFontState st{};
        st.font_ = static_cast<uint32_t>(shared::desktopfont::read());
        st.style_ = static_cast<uint32_t>(shared::desktopfont::readStyle());
        shared::XBusMessage resp = msg;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case shared::FontManagerOpcode::SetDesktopFont: {   // (Settings only: the dispatcher)
        shared::DesktopFontState want{};
        std::memcpy(&want, msg.payload_, sizeof(want));
        const auto font = shared::desktopfont::fromWire(want.font_);
        const auto style = shared::desktopfont::styleFromWire(want.style_);
        const bool saved = saveDesktopFont(font, style);
        shared::DesktopFontState st{};
        st.font_ = static_cast<uint32_t>(shared::desktopfont::read());
        st.style_ = static_cast<uint32_t>(shared::desktopfont::readStyle());
        shared::XBusMessage resp = msg;
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (saved) {
            std::cout << "[FontManager] the desktop's font: " << shared::desktopfont::line(font, style)
                      << " (apps opened from now on)\n";
            shared::XBusMessage b{};
            b.magic_ = shared::XBUS_MAGIC;
            std::strncpy(b.service_name_, "com.freebsdx.FontManager", sizeof(b.service_name_) - 1);
            b.opcode_ = static_cast<uint32_t>(shared::FontManagerOpcode::DesktopFontChanged);
            std::memcpy(b.payload_, &st, sizeof(st));
            xserver::BroadcastXBusMessage(b);
        }
        break;
    }

    default:
        sendStatus(client, msg, false, "Unknown opcode");
        break;
    }
}

} // namespace fbx
