#include "xserver/open_files_service.h"

#include "shared/app_data.h"
#include "shared/logger.h"
#include "xserver/config_service.h"
#include "xserver/desktop_services.h"
#include "xserver/ipc_socket.h"
#include "xserver/media_folder_service.h"
#include "xserver/open_files.h"
#include "xserver/peer_identity.h"
#include "xserver/user_files.h"

#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fbx::xserver {

namespace {
std::mutex g_mutex;
OpenFiles g_files;
struct Client { std::weak_ptr<IpcSocket> socket; uint64_t id; };
std::vector<Client> g_clients;
uint64_t g_next = 1;
std::string g_written;                                 // what the file says

std::string path() { return shared::appdata::desktop("open-files"); }

void saveLocked() {
    const std::string text = ConfigService::get("shell.restore", "0") == "1" ? g_files.text() : std::string{};
    if (text == g_written) return;
    if (text.empty()) (void)::unlink(path().c_str());
    else if (!userfiles::writeFileAtomic(path(), text, 0600)) return;       // (tried again in a second)
    g_written = text;
}

// The text beside a message: an ordinary memory object of a sane size.
std::optional<std::string> textIn(int fd) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<size_t>(st.st_size) > shared::kMostOpenFilesText)
        return std::nullopt;
    std::string s(static_cast<size_t>(st.st_size), '\0');
    if (::pread(fd, s.data(), s.size(), 0) != st.st_size) return std::nullopt;
    return s;
}

UniqueFd textOut(const std::string& text) {
    UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd || ::ftruncate(fd.get(), static_cast<off_t>(text.size())) != 0 ||
        ::pwrite(fd.get(), text.data(), text.size(), 0) != static_cast<ssize_t>(text.size()))
        return {};
    return fd;
}
}  // namespace

void OpenFilesService::init() noexcept try {
    std::lock_guard lock(g_mutex);
    g_written = userfiles::readFile(path()).value_or("");
    g_files.begin(g_written);
} catch (...) {}

void OpenFilesService::given(const IpcSocket& client, const std::string& path) noexcept try {
    const std::string app = verifiedAppId(client.fd());
    std::lock_guard lock(g_mutex);
    g_files.given(app, path);
} catch (...) {}

void OpenFilesService::tick() noexcept try {
    std::lock_guard lock(g_mutex);
    const auto now = OpenFiles::Clock::now();
    std::erase_if(g_clients, [now](const Client& c) {
        if (!c.socket.expired()) return false;
        g_files.ended(c.id, now);
        return true;
    });
    g_files.second(now);
    saveLocked();
} catch (...) {}

void OpenFilesService::handleMessage(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd) noexcept try {
    using O = shared::OpenFilesOpcode;
    if (!client) return;
    const auto op = static_cast<O>(msg.opcode_);
    std::string out;
    if (op == O::Now) {
        const std::string app = verifiedAppId(client->fd());
        if (app.empty()) return;
        OpenFiles::May may;
        may.anywhere = peer::isOneOf(client->fd(), {"files"});
        may.beside = peer::isOneOf(client->fd(), {"imageviewer"});
        for (const char* a : {"imageviewer", "videoplayer"}) if (peer::isOneOf(client->fd(), {a})) may.folder = MediaFolderService::store().get(a);
        const std::string text = textIn(fd.get()).value_or("");
        std::vector<std::string> files;
        for (const auto f : OpenFiles::cut(text, '\n')) files.emplace_back(f);
        std::lock_guard lock(g_mutex);
        auto it = std::ranges::find_if(g_clients, [&](const Client& c) { return c.socket.lock() == client; });
        if (it == g_clients.end()) it = g_clients.insert(it, {client, g_next++});
        g_files.now(it->id, app, files, may);
        saveLocked();
        return;
    }
    if (!client->isTrusted()) return;                  // (the rest is the shell's)
    if (op == O::Given) {
        const auto text = textIn(fd.get()).value_or("");
        const auto lines = OpenFiles::cut(text, '\n');
        std::lock_guard lock(g_mutex);
        if (lines.size() == 2) g_files.given(std::string(lines[0]), std::string(lines[1]), true);
        return;
    }
    if (op != O::Last) return;
    {
        std::lock_guard lock(g_mutex);
        out = OpenFiles::write(g_files.last());
    }
    UniqueFd with = out.empty() ? UniqueFd{} : textOut(out);
    shared::XBusMessage reply = msg;
    std::memset(reply.payload_, 0, sizeof(reply.payload_));
    const uint32_t size = with ? static_cast<uint32_t>(out.size()) : 0;
    std::memcpy(reply.payload_, &size, sizeof(size));
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&reply), sizeof(reply)}, false, with ? with.get() : -1);
} catch (...) {}

}  // namespace fbx::xserver
