// xsmb — one shared folder of another computer (SMB 2 or 3) for the desktop, as the user:
// answers on descriptor 0 as xmtp does for a phone (mtp_wire.h). It signs in first, then goes
// into a sandbox: that connection and that socket are all it has.
//
// Our own SMB client (xserver/smb/, MIT, written from Microsoft's published specifications), no
// longer Samba's libsmbclient (GPL version 3).

#include "xserver/bare_name.h"
#include "xserver/share_serve.h"
#include "xserver/smb/smb_client.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/capsicum.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace fbx::xserver;

namespace {

constexpr int kSock = 0;
constexpr int kDeep = 64;
constexpr int kTimeoutMs = 15000;

// What the desktop is told, as the libsmbclient helper told it.
int why(int e) {
    switch (e) {
    case 0: return EIO;
    case EPERM: return EACCES;                                   // (a wrong password)
    case EPROTO: return EIO;
    case ENOTCAPABLE: case ECAPMODE: case EPIPE: case ECONNRESET: case ECONNABORTED: case ESHUTDOWN: case EBADF:
    case ETIMEDOUT: return ENOTCONN;                              // (asleep, or the server's gone)
    default: return e;
    }
}

// A TCP connection to the computer, within the time allowed. EHOSTUNREACH for a name nobody
// knows or a computer that doesn't answer. A bare name DNS doesn't know ("NAS") is asked on the
// local network as Windows asks it: LLMNR, then NetBIOS.
int dial(const std::string& computer, uint16_t port, int& out) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(port);
    addrinfo near{};
    sockaddr_in near_at{};
    if (::getaddrinfo(computer.c_str(), service.c_str(), &hints, &found) != 0 || !found) {
        found = nullptr;
        const auto at = fbx::xserver::bare::lookup(computer);
        if (!at) return EHOSTUNREACH;
        near_at = *at;
        near_at.sin_port = htons(port);
        near.ai_family = AF_INET;
        near.ai_socktype = SOCK_STREAM;
        near.ai_addr = reinterpret_cast<sockaddr*>(&near_at);
        near.ai_addrlen = sizeof near_at;
    }
    int e = EHOSTUNREACH;
    for (addrinfo* a = found ? found : &near; a; a = a->ai_next) {
        const int fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, a->ai_addr, a->ai_addrlen) != 0 && errno != EINPROGRESS) { ::close(fd); continue; }
        pollfd pf{fd, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof(err);
        if (::poll(&pf, 1, kTimeoutMs) == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
            const int flags = ::fcntl(fd, F_GETFL);
            (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            const int one = 1;
            (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
            out = fd;
            e = 0;
            break;
        }
        ::close(fd);
    }
    if (found) ::freeaddrinfo(found);
    return e;
}

struct Item {
    std::string name;
    bool        folder = false;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    std::string path;                                            // (get's)
    bool        link = false;                                    // a junction or the like: never gone into to delete
};

class Folder {
public:
    using Item = ::Item;
    using Sink = std::function<bool(const uint8_t*, size_t)>;
    using Source = std::function<size_t(uint8_t*, size_t)>;

    ~Folder() { if (fd_ >= 0) ::close(fd_); }

    int start(const shares::SignIn& in) {
        if (int e = dial(in.computer, in.port, fd_)) return e;
        c_ = std::make_unique<smb::Client>(fd_, kTimeoutMs);
        const int e = c_->signIn(in.computer, in.user, in.password);
        return e == 0 ? 0 : why(e);
    }

    // The folders the computer says it shares. (Not in the sandbox, which this then has no need
    // of: nothing's done after it.)
    int folders(const shares::SignIn& in, std::vector<std::string>& out) {
        if (const int e = start(in)) return e;
        const rlimit none{0, 0};
        (void)::setrlimit(RLIMIT_NPROC, &none);                  // (it starts nothing)
        std::vector<std::string> all;
        if (const int e = c_->shares(all)) return why(e);
        for (auto& n : all) if (out.size() < 1000) out.push_back(std::move(n));
        return 0;
    }

    int connect(const shares::SignIn& in) {
        if (const int e = start(in)) return e;
        if (const int e = c_->share(in.folder)) return why(e);
        std::vector<Item> top;
        return list("", top);
    }

    int list(const std::string& path, std::vector<Item>& out) {
        out.clear();
        std::vector<smb::Entry> got;
        if (const int e = c_->list(path, got)) return why(e);
        for (auto& g : got) {
            Item i;
            i.name = std::move(g.name);
            i.folder = g.info.folder();
            i.size = i.folder ? 0 : g.info.size;
            i.mtime = g.info.written;
            i.link = (g.info.attributes & 0x400) != 0;           // (a reparse point)
            out.push_back(std::move(i));
        }
        return 0;
    }

    int get(const std::string& path, Item& item) {
        smb::Info info;
        if (const int e = c_->stat(path, info)) return why(e);
        item.path = path;
        item.name = path.substr(path.rfind('/') + 1);
        item.folder = info.folder();
        item.size = item.folder ? 0 : info.size;
        item.mtime = info.written;
        return 0;
    }

    int download(const Item& item, const Sink& sink) {
        const int e = c_->download(item.path, sink);
        return e == 0 || e == ECANCELED ? e : why(e);
    }

    // A file goes there under a hidden name and gets its own once it's whole. The name is taken
    // first, by an empty file that can only be made if nothing has it; the rename then replaces
    // that one alone.
    int make(const std::string& folder, const std::string& name, bool is_folder, uint64_t size, const Source& source) {
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) return EINVAL;
        if (!shares::goodNewName(name)) return EILSEQ;
        const std::string whole = folder.empty() ? name : folder + "/" + name;
        if (is_folder) { const int e = c_->makeFolder(whole); return e ? why(e) : 0; }
        smb::Info info;
        if (c_->stat(whole, info) == 0) return EEXIST;
        uint32_t r = 0;
        if (::getrandom(&r, sizeof(r), 0) != sizeof(r)) return EIO;
        char hidden[40];
        std::snprintf(hidden, sizeof(hidden), ".freebsdx-%08x.part", r);
        const std::string part = folder.empty() ? hidden : folder + "/" + hidden;
        uint64_t sent = 0;
        int e = c_->makeFile(part, source, &sent);
        if (e == EEXIST) e = EIO;                                // (the hidden name: not the one asked for)
        else if (e) e = why(e);
        if (e == 0 && sent != size) e = ECANCELED;               // (it was stopped, or what was copied got shorter)
        if (e == 0) { e = c_->makeFile(whole, [](uint8_t*, size_t) { return size_t{0}; }); if (e) e = why(e); }
        if (e == 0) {
            if ((e = c_->rename(part, whole, true)) == 0) return 0;
            e = why(e);
            if (c_->stat(whole, info) == 0 && info.size == 0) (void)c_->remove(whole);
        }
        (void)c_->remove(part);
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
        smb::Room room;
        return c_->space(path, room) == 0 ? room.free : 0;
    }

private:
    int removeOne(const std::string& path, const Item& what, int depth) {
        if (what.folder && !what.link) {
            if (depth > kDeep) return ELOOP;
            std::vector<Item> in;
            if (const int e = list(path, in)) return e;
            for (const auto& i : in)
                if (const int e = removeOne(path + "/" + i.name, i, depth + 1)) return e;
        }
        const int e = c_->remove(path);
        return e ? why(e) : 0;
    }

    int fd_ = -1;
    std::unique_ptr<smb::Client> c_;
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
