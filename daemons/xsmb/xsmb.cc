// xsmb — one shared folder of another computer (SMB 2 or 3) for the desktop, as the user:
// answers on descriptor 0 as xmtp does for a phone (mtp_wire.h). It signs in first, then goes
// into a sandbox: that connection and that socket are all it has.
//
// Uses Samba's libsmbclient (GPL version 3): built only where that is, and never part of the
// desktop's own package.

#include "xserver/share_serve.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <libsmbclient.h>
#include <string>
#include <sys/capsicum.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver;

namespace {

constexpr int kSock = 0;
constexpr size_t kPiece = 1 << 20;
constexpr int kDeep = 64;

// Samba's library asked for the password again: its connection has gone, and it's making another.
// In the sandbox it can't, and says EACCES (as of a folder that isn't to be read).
bool g_lost = false;

// The connection has gone (in the sandbox no other can be made): said as one thing.
int why(int e) {
    if (g_lost) return ENOTCONN;
    switch (e) {
    case 0: return EIO;                                          // (it failed without saying why)
    case ENOTCAPABLE: case ECAPMODE: case EPIPE: case ECONNRESET: case ECONNABORTED: case ESHUTDOWN: case EBADF:
    case ETIMEDOUT: return ENOTCONN;                              // (asleep; the library has given it up too)
    default: return e;
    }
}

struct Item {
    std::string name;
    bool        folder = false;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    std::string path;                                            // (get's)
    bool        link = false;                                    // a junction or the like: never gone into to delete
};

void put(char* to, int room, const std::string& s) {
    if (room <= 0) return;
    const size_t n = std::min(s.size(), static_cast<size_t>(room - 1));
    std::memcpy(to, s.data(), n);
    to[n] = '\0';
}

// (libsmbclient asks for the password as it connects, and so only before the sandbox.)
const shares::SignIn* g_who = nullptr;
void who(SMBCCTX*, const char*, const char*, char* group, int group_room, char* user, int user_room, char* pw, int pw_room) {
    if (!g_who) { g_lost = true; return; }
    const size_t at = g_who->user.find('\\');
    if (at != std::string::npos) put(group, group_room, g_who->user.substr(0, at));
    put(user, user_room, g_who->user.empty() ? "guest" : g_who->user.substr(at == std::string::npos ? 0 : at + 1));
    put(pw, pw_room, g_who->password);
}

class Folder {
public:
    using Item = ::Item;
    using Sink = std::function<bool(const uint8_t*, size_t)>;
    using Source = std::function<size_t(uint8_t*, size_t)>;

    int start(const shares::SignIn& in) {
        computer_ = in.computer;
        folder_ = in.folder;
        (void)::setenv("HOME", "/nonexistent", 1);               // (nobody's own Samba settings)
        c_ = smbc_new_context();
        if (!c_) return ENOMEM;
        smbc_setDebug(c_, 0);
        smbc_setOptionDebugToStderr(c_, 1);
        smbc_setFunctionAuthDataWithContext(c_, who);
        smbc_setPort(c_, in.port);
        smbc_setTimeout(c_, 15000);
        smbc_setOptionUseKerberos(c_, 0);
        smbc_setOptionNoAutoAnonymousLogin(c_, 1);               // (a wrong password isn't quietly a guest)
        // Its open connection is found again by these. Untold, it looks for one of this computer's own
        // user, and finding none signs in anew: without the password, and so refused.
        const size_t split = in.user.find('\\');
        smbc_setUser(c_, in.user.empty() ? "guest" : in.user.substr(split == std::string::npos ? 0 : split + 1).c_str());
        if (split != std::string::npos) smbc_setWorkgroup(c_, in.user.substr(0, split).c_str());
        if (!smbc_init_context(c_)) return why(errno);
        if (const int e = settings(!in.user.empty())) return e;
        if (!smbc_setOptionProtocols(c_, "SMB2", "SMB3")) return ENOTSUP;
        // (A guest has no password to make a key from: asked for, it's refused.)
        smbc_setOptionSmbEncryptionLevel(c_, in.user.empty() ? SMBC_ENCRYPTLEVEL_NONE : SMBC_ENCRYPTLEVEL_REQUEST);
        return 0;
    }

    // The folders the computer says it shares. (Not in the sandbox, which this then has no need of:
    // it's a connection of its own, and nothing's done after it.)
    int folders(const shares::SignIn& in, std::vector<std::string>& out) {
        if (const int e = start(in)) return e;
        const rlimit none{0, 0};
        (void)::setrlimit(RLIMIT_NPROC, &none);                  // (it starts nothing)
        g_who = &in;
        errno = 0;
        SMBCFILE* d = smbc_getFunctionOpendir(c_)(c_, at("").c_str());
        const int e = d ? 0 : why(errno);
        while (const smbc_dirent* f = d ? smbc_getFunctionReaddir(c_)(c_, d) : nullptr)
            if (f->smbc_type == SMBC_FILE_SHARE && out.size() < 1000) out.emplace_back(f->name);
        if (d) (void)smbc_getFunctionClosedir(c_)(c_, d);
        g_who = nullptr;
        return e == EINVAL ? EHOSTUNREACH : e;
    }

    int connect(const shares::SignIn& in) {
        if (const int e = start(in)) return e;
        g_who = &in;
        std::vector<Item> top;
        const int e = list("", top);
        g_who = nullptr;
        return e == EINVAL ? EHOSTUNREACH : e;                   // (its word for a computer nobody knows; the names were looked at)
    }

    int list(const std::string& path, std::vector<Item>& out) {
        out.clear();
        errno = 0;
        SMBCFILE* d = smbc_getFunctionOpendir(c_)(c_, at(path).c_str());
        if (!d) return why(errno);
        errno = 0;
        while (const libsmb_file_info* f = smbc_getFunctionReaddirPlus(c_)(c_, d)) {
            const std::string n = f->name ? f->name : "";
            if (n.empty() || n == "." || n == "..") continue;
            Item i;
            i.name = n;
            i.folder = (f->attrs & SMBC_DOS_MODE_DIRECTORY) != 0;
            i.size = i.folder ? 0 : f->size;
            i.mtime = f->mtime_ts.tv_sec;
            i.link = (f->attrs & 0x400) != 0;                    // (a reparse point)
            out.push_back(std::move(i));
            if (out.size() > 1000000) { errno = EFBIG; break; }
        }
        const int e = errno;
        (void)smbc_getFunctionClosedir(c_)(c_, d);
        return e ? why(e) : 0;
    }

    int get(const std::string& path, Item& item) {
        struct stat st{};
        errno = 0;
        if (smbc_getFunctionStat(c_)(c_, at(path).c_str(), &st) != 0) return why(errno);
        item.path = path;
        item.name = path.substr(path.rfind('/') + 1);
        item.folder = S_ISDIR(st.st_mode);
        item.size = item.folder ? 0 : static_cast<uint64_t>(st.st_size);
        item.mtime = st.st_mtime;
        return 0;
    }

    int download(const Item& item, const Sink& sink) {
        errno = 0;
        SMBCFILE* f = smbc_getFunctionOpen(c_)(c_, at(item.path).c_str(), O_RDONLY, 0);
        if (!f) return why(errno);
        std::vector<uint8_t> buf(kPiece);
        int e = 0;
        for (;;) {
            errno = 0;
            const ssize_t n = smbc_getFunctionRead(c_)(c_, f, buf.data(), buf.size());
            if (n < 0) { e = why(errno); break; }
            if (n == 0) break;
            if (!sink(buf.data(), static_cast<size_t>(n))) { e = ECANCELED; break; }
        }
        (void)smbc_getFunctionClose(c_)(c_, f);
        return e;
    }

    // A file goes there under a hidden name and gets its own once it's whole. A rename there
    // replaces what has the name, so the name is taken first, by an empty file that can only be
    // made if nothing has it.
    int make(const std::string& folder, const std::string& name, bool is_folder, uint64_t size, const Source& source) {
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) return EINVAL;
        if (!shares::goodNewName(name)) return EILSEQ;
        const std::string whole = at(folder.empty() ? name : folder + "/" + name);
        errno = 0;
        if (is_folder) return smbc_getFunctionMkdir(c_)(c_, whole.c_str(), 0755) == 0 ? 0 : why(errno);
        struct stat st{};
        if (smbc_getFunctionStat(c_)(c_, whole.c_str(), &st) == 0) return EEXIST;
        if (errno != ENOENT) return why(errno);
        uint32_t r = 0;
        if (::getrandom(&r, sizeof(r), 0) != sizeof(r)) return EIO;
        char hidden[40];
        std::snprintf(hidden, sizeof(hidden), ".freebsdx-%08x.part", r);
        const std::string part = at(folder.empty() ? hidden : folder + "/" + hidden);
        int e = fill(part, size, source);
        if (e == EEXIST) return EIO;                             // (the hidden name: not the one asked for)
        if (e == 0) e = take(whole);
        if (e == 0) {
            errno = 0;
            if (smbc_getFunctionRename(c_)(c_, part.c_str(), c_, whole.c_str()) == 0) return 0;
            e = why(errno);
            if (e == EEXIST) e = EIO;                            // (ours was in the way: not the user's to answer for)
            if (smbc_getFunctionStat(c_)(c_, whole.c_str(), &st) == 0 && st.st_size == 0) (void)smbc_getFunctionUnlink(c_)(c_, whole.c_str());
        }
        (void)smbc_getFunctionUnlink(c_)(c_, part.c_str());
        return e;
    }

    int remove(const std::string& path) {
        if (path.empty()) return EPERM;                          // (never the shared folder itself)
        const size_t cut = path.rfind('/');
        const std::string name = path.substr(cut == std::string::npos ? 0 : cut + 1);
        std::vector<Item> beside;                                // (as listed: whether it's a link is only said there)
        if (const int e = list(cut == std::string::npos ? "" : path.substr(0, cut), beside)) return e;
        const auto it = std::find_if(beside.begin(), beside.end(), [&](const Item& i) { return i.name == name; });
        return it == beside.end() ? ENOENT : removeOne(path, *it, 0);
    }

    uint64_t space(const std::string& path) {
        struct statvfs v{};
        std::string a = at(path);
        if (smbc_getFunctionStatVFS(c_)(c_, a.data(), &v) != 0) return 0;
        return static_cast<uint64_t>(v.f_bavail) * v.f_bsize * (v.f_frsize ? v.f_frsize : 1);   // (bytes in a sector, sectors in a block)
    }

private:
    std::string at(const std::string& path) const { return shares::address(computer_, folder_, path); }

    // What only a settings file can say: signed, both ways, so that nobody between can change
    // what's sent. A guest has no password to sign with: signed then if the server can.
    int settings(bool signed_only) {
        char name[] = "/tmp/xsmb-XXXXXX";
        const int fd = ::mkstemp(name);
        if (fd < 0) return errno;
        const std::string text = std::string("[global]\nclient min protocol = SMB2\nclient max protocol = SMB3\nclient ipc min protocol = SMB2\n") +
                                 "client signing = " + (signed_only ? "required" : "desired") + "\nclient ipc signing = " + (signed_only ? "required" : "desired") +
                                 "\nclient NTLMv2 auth = yes\nclient use spnego = yes\nname resolve order = host bcast\n";
        const bool wrote = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
        ::close(fd);
        const bool took = wrote && smbc_setConfiguration(c_, name) == 0;
        (void)::unlink(name);
        return took ? 0 : EIO;
    }

    int fill(const std::string& to, uint64_t size, const Source& source) {
        errno = 0;
        SMBCFILE* f = smbc_getFunctionOpen(c_)(c_, to.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (!f) return why(errno);
        std::vector<uint8_t> buf(kPiece);
        uint64_t sent = 0;
        int e = 0;
        while (e == 0) {
            const size_t n = source(buf.data(), buf.size());
            if (n == 0) break;
            for (size_t done = 0; done < n && e == 0;) {
                errno = 0;
                const ssize_t w = smbc_getFunctionWrite(c_)(c_, f, buf.data() + done, n - done);
                if (w <= 0) e = why(errno);
                else done += static_cast<size_t>(w);
            }
            sent += n;
        }
        errno = 0;
        if (smbc_getFunctionClose(c_)(c_, f) != 0 && e == 0) e = why(errno);   // (a full disk may say so only now)
        if (e == 0 && sent != size) e = ECANCELED;               // (it was stopped, or what was copied got shorter)
        return e;
    }

    int take(const std::string& name) {
        errno = 0;
        SMBCFILE* f = smbc_getFunctionOpen(c_)(c_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (!f) return why(errno);
        errno = 0;
        return smbc_getFunctionClose(c_)(c_, f) == 0 ? 0 : why(errno);
    }

    int removeOne(const std::string& path, const Item& what, int depth) {
        errno = 0;
        if (!what.folder) return smbc_getFunctionUnlink(c_)(c_, at(path).c_str()) == 0 ? 0 : why(errno);
        if (!what.link) {
            if (depth > kDeep) return ELOOP;
            std::vector<Item> in;
            if (const int e = list(path, in)) return e;
            for (const auto& i : in)
                if (const int e = removeOne(path + "/" + i.name, i, depth + 1)) return e;
        }
        errno = 0;
        return smbc_getFunctionRmdir(c_)(c_, at(path).c_str()) == 0 ? 0 : why(errno);
    }

    SMBCCTX* c_ = nullptr;                                       // (as long as xsmb runs)
    std::string computer_, folder_;
};

}  // namespace

int main() {
    const rlimit none{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &none);                       // (a password may still be in its memory)
    Folder folder;
    return shares::run(kSock, folder, [&](const shares::SignIn& in, Folder& f) {
        if (const int e = f.connect(in)) return e;
        (void)::setrlimit(RLIMIT_FSIZE, &none);
        (void)::setrlimit(RLIMIT_NPROC, &none);
        if (::cap_enter() != 0) { std::fprintf(stderr, "[xsmb] no sandbox: %d\n", errno); return EPERM; }
        return 0;
    }, [](const shares::SignIn& in, Folder& f, std::vector<std::string>& out) { return f.folders(in, out); });
}
