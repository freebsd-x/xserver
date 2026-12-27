#include "xserver/net_shares.h"

#include "shared/app_data.h"
#include "shared/personal_data.h"
#include "shared/protocol.h"
#include "xserver/keychain_store.h"
#include "xserver/nearby.h"
#include "xserver/share_names.h"
#include "xserver/unique_fd.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <strings.h>
#include <unistd.h>

namespace fbx::xserver::netshares {

namespace {

std::mutex g_mu;                                                 // the list, and its file
std::string g_file;

std::string file() { return g_file.empty() ? fbx::shared::appdata::desktop("shares") : g_file; }
constexpr const char* kKeychain = "Shared folder";               // (what Settings' list of them says it is)

std::string rootOf(const Saved& s) { return "/network/" + s.name(); }

// (Windows doesn't tell capitals from small letters in either.)
bool same(const Saved& a, const std::string& computer, const std::string& folder) {
    return ::strcasecmp(a.computer.c_str(), computer.c_str()) == 0 && ::strcasecmp(a.folder.c_str(), folder.c_str()) == 0;
}

std::vector<Saved> read() {
    std::ifstream f(file(), std::ios::binary);
    std::stringstream all;
    all << f.rdbuf();
    std::vector<Saved> out;
    for (const auto& fields : fbx::shared::personal::readRecords(all.str())) {
        Saved s;
        for (const auto& [k, v] : fields) {
            if (k == "computer") s.computer = v;
            else if (k == "folder") s.folder = v;
            else if (k == "user") s.user = v;
            else if (k == "kept") s.kept = v == "1";
            else if (k == "address" && shares::goodAddress(v)) s.address = v;
        }
        // (The file may have been changed by hand: only what could have been added.)
        if (!shares::goodComputer(s.computer) || !shares::goodFolder(s.folder) || !shares::goodUser(s.user) || out.size() >= kMost) continue;
        if (std::none_of(out.begin(), out.end(), [&](const Saved& o) { return same(o, s.computer, s.folder); })) out.push_back(std::move(s));
    }
    return out;
}

int write(const std::vector<Saved>& all) {
    std::vector<fbx::shared::personal::Fields> records;
    for (const auto& s : all) {
        records.push_back({{"computer", s.computer}, {"folder", s.folder}, {"user", s.user}});
        if (s.kept) records.back().emplace_back("kept", "1");
        if (!s.address.empty()) records.back().emplace_back("address", s.address);
    }
    const std::string text = fbx::shared::personal::writeRecords(records), to = file(), part = to + ".new";
    UniqueFd fd(::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.isValid()) return errno;
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = ::write(fd.get(), text.data() + at, text.size() - at);
        if (n <= 0) { const int e = n < 0 ? errno : EIO; (void)::unlink(part.c_str()); return e; }
        at += static_cast<size_t>(n);
    }
    if (::fsync(fd.get()) != 0 || ::rename(part.c_str(), to.c_str()) != 0) { const int e = errno; (void)::unlink(part.c_str()); return e; }
    return 0;
}

// It couldn't be found, or didn't answer; not: it answered, and said no.
bool notThere(int e) {
    switch (e) {
        case 0: case EINVAL: case EACCES: case EPERM: case ENOENT: case ENODEV: case ENOTSUP: case EPROTONOSUPPORT: return false;
        default: return true;
    }
}

}  // namespace

std::vector<Saved> list() {
    std::vector<Saved> all;
    { std::lock_guard lk(g_mu); all = read(); }
    for (auto& s : all) {
        const std::string root = rootOf(s);
        if (!mediaops::owns(root)) continue;
        if (mediaops::lost(root)) mediaops::close(root);
        else s.path = root;
    }
    std::sort(all.begin(), all.end(), [](const Saved& a, const Saved& b) { return ::strcasecmp(a.name().c_str(), b.name().c_str()) < 0; });
    return all;
}

int open(const mediaops::Share& share, std::string& path, const Password& how) {
    Saved it{share.computer, share.folder, share.user, {}, false, share.address};
    if (!shares::goodComputer(it.computer) || !shares::goodFolder(it.folder) || !shares::goodUser(it.user)) return EINVAL;
    {
        std::lock_guard lk(g_mu);
        const auto all = read();
        // (Written before in other capitals: it stays as it was, and so does its path.)
        const auto was = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return same(s, it.computer, it.folder); });
        if (was != all.end()) { it.computer = was->computer; it.folder = was->folder; if (it.address.empty()) it.address = was->address; }
        else if (all.size() >= kMost) return EMFILE;
    }
    if (how.use_kept || how.keep) {
        const auto now = keychain::state();
        if (now != keychain::State::Open) {
            if (how.keychain.empty()) return now == keychain::State::New ? shared::kShareKeychainNew : shared::kShareKeychainLocked;
            if (!keychain::unlock(how.keychain)) return shared::kShareKeychainWrong;
        }
    }
    const std::string root = rootOf(it);
    {
        mediaops::Share with = share;
        struct Wipe { std::string& s; ~Wipe() { ::explicit_bzero(s.data(), s.size()); } } wipe{with.password};
        if (how.use_kept) {
            auto kept = keychain::get(kKeychain, it.name());
            if (!kept) return shared::kShareNotKept;
            with.password = *kept;
            ::explicit_bzero(kept->data(), kept->size());
        }
        const bool secret = how.use_kept || !with.password.empty(), chosen = !share.address.empty();
        bool looked = false;
        if (secret && !chosen && !it.address.empty()) {
            const std::string now = nearby::addressOf(it.computer, it.address);
            looked = true;
            if (now != it.address) {
                if (!now.empty() || nearby::answers(it.address)) { path = now.empty() ? it.address : now; return shared::kShareMoved; }
                it.address.clear();                              // (nobody's there: its name may be one that can be looked up)
            }
        }
        with.address = it.address;
        int e = mediaops::openShare(root, with);
        if (notThere(e) && !looked && !chosen) {
            if (const std::string now = nearby::addressOf(it.computer); !now.empty() && now != it.address) {
                if (how.use_kept) { path = now; return shared::kShareMoved; }
                with.address = it.address = now;
                e = mediaops::openShare(root, with);
            }
        }
        if (e) return e;
        // (Not kept after all, if it can't be: it's open, and asked for the next time.)
        if (how.use_kept) it.kept = true;
        else if (how.keep) it.kept = keychain::put(kKeychain, it.name(), with.password) == 0;
        if (!it.kept) (void)keychain::erase(kKeychain, it.name());
    }
    path = root;
    std::lock_guard lk(g_mu);
    auto all = read();
    std::erase_if(all, [&](const Saved& s) { return same(s, it.computer, it.folder); });
    all.push_back(it);
    if (const int e = write(all)) { mediaops::close(root); return e; }   // (one that isn't in the list couldn't be closed)
    return 0;
}

int folders(mediaops::Share& share, std::vector<std::string>& out) {
    int e = mediaops::shareFolders(share, out);
    if (notThere(e) && share.address.empty()) {
        share.address = nearby::addressOf(share.computer);
        if (!share.address.empty()) e = mediaops::shareFolders(share, out);
    }
    return e;
}

std::string foldersText(int e) {
    switch (e) {
        case EACCES:
        case EPERM:  return "The name or the password isn't right, or that user isn't told which folders there are. Then type the folder's name.";
        case ENOENT:
        case ENODEV: return "That computer doesn't say which folders it shares. Type the folder's name.";
        default:     return openText(e);
    }
}

int close(const std::string& path) {
    if (!owns(path) || path.find('/', sizeof("/network/") - 1) != std::string::npos) return ENOENT;
    mediaops::close(path);
    return 0;
}

int forget(const std::string& computer, const std::string& folder) {
    std::lock_guard lk(g_mu);
    auto all = read();
    const auto it = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return same(s, computer, folder); });
    if (it == all.end()) return ENOENT;
    mediaops::close(rootOf(*it));
    if (it->kept) (void)keychain::erase(kKeychain, it->name());
    all.erase(it);
    return write(all);
}

int forgetPassword(const std::string& computer, const std::string& folder) {
    std::lock_guard lk(g_mu);
    auto all = read();
    const auto it = std::find_if(all.begin(), all.end(), [&](const Saved& s) { return same(s, computer, folder); });
    if (it == all.end()) return ENOENT;
    (void)keychain::erase(kKeychain, it->name());
    it->kept = false;
    return write(all);
}

bool owns(const std::string& path) { return path.starts_with("/network/") && mediaops::owns(path); }

std::string openText(int e) {
    switch (e) {
        case 0:       return "";
        case EINVAL:  return "That can't be the name of a computer, a shared folder or a user.";
        case EACCES:
        case EPERM:   return "The name or the password isn't right, or the folder isn't shared with that user.";
        case ENOENT:
        case ENODEV:  return "That computer shares no folder of that name.";
        case ENOTSUP: return "Install freebsd-x-shares to open shared folders.";
        case EPROTONOSUPPORT: return "The installed freebsd-x-shares doesn't go with this desktop. Install the updates.";
        case shared::kShareKeychainNew:
        case shared::kShareKeychainLocked: return "The keychain is locked.";
        case shared::kShareKeychainWrong:  return "That isn't the keychain's password.";
        case shared::kShareNotKept:        return "Its password isn't in the keychain any more.";
        case EMFILE:  return "There are too many shared folders in the list. Remove one first.";
        default:      return "That computer can't be found, or doesn't answer. Check its name, and that it's on. (One that only knows SMB1 is too old.)";
    }
}

void setFile(std::string path) { g_file = std::move(path); }

}  // namespace fbx::xserver::netshares
