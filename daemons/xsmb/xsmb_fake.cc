// A made-up xsmb, for tests and never installed: a folder on this disk as another computer's
// shared one. FBX_FAKE_SHARES names a folder with, for each share, a folder of that name; beside
// it, "<name>.password" (what it takes, if there is one) and "<name>.lost" (there: the connection
// has gone). A file ".at" there: the computer answers at the address in it, and its name can't
// be looked up; ".password": what it takes to be told which folders there are;
// ".slow": that's only said when it has gone (20 s at most).

#include "xserver/share_serve.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>

using namespace fbx::xserver;
namespace fs = std::filesystem;

namespace {

struct Item {
    std::string name;
    bool        folder = false;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    fs::path    path;
};

class Folder {
public:
    using Item = ::Item;
    static int find(const shares::SignIn& in, fs::path& all) {
        const char* a = std::getenv("FBX_FAKE_SHARES");
        if (!a) return EHOSTUNREACH;
        all = a;
        std::string at = "nas.local";
        if (std::ifstream f(all / ".at"); f) std::getline(f, at);
        return in.computer == at ? 0 : EHOSTUNREACH;
    }
    int folders(const shares::SignIn& in, std::vector<std::string>& out) {
        fs::path all;
        if (const int e = find(in, all)) return e;
        if (std::ifstream f(all / ".password"); f) {
            std::string want;
            std::getline(f, want);
            if (in.password != want) return EACCES;
        }
        std::error_code e;
        for (int i = 0; i < 400 && fs::exists(all / ".slow", e); ++i) ::usleep(50000);
        for (const auto& x : fs::directory_iterator(all, e)) if (x.is_directory()) out.push_back(x.path().filename().string());
        out.push_back("IPC$");
        out.push_back("not/a name");
        return e.value();
    }
    int connect(const shares::SignIn& in) {
        fs::path all;
        if (const int e = find(in, all)) return e;
        top_ = all / in.folder;
        if (!fs::is_directory(top_)) return ENOENT;
        if (std::ifstream f(top_.string() + ".password"); f) {
            std::string want;
            std::getline(f, want);
            if (in.password != want) return EACCES;
        }
        return lost();
    }
    int list(const std::string& path, std::vector<Item>& out) {
        if (const int e = lost()) return e;
        out.clear();
        std::error_code e;
        for (const auto& x : fs::directory_iterator(top_ / path, e)) {
            Item i;
            if (of(x.path(), i) == 0) out.push_back(std::move(i));
        }
        return e.value();
    }
    int get(const std::string& path, Item& i) {
        if (const int e = lost()) return e;
        return of(top_ / path, i);
    }
    int download(const Item& i, const std::function<bool(const uint8_t*, size_t)>& sink) {
        std::ifstream f(i.path, std::ios::binary);
        std::vector<char> b(256 * 1024);
        while (f.read(b.data(), static_cast<std::streamsize>(b.size())), f.gcount() > 0) {
            if (const int e = lost()) return e;
            if (!sink(reinterpret_cast<const uint8_t*>(b.data()), static_cast<size_t>(f.gcount()))) return ECANCELED;
        }
        return 0;
    }
    int make(const std::string& folder, const std::string& name, bool is_folder, uint64_t size, const std::function<size_t(uint8_t*, size_t)>& source) {
        if (const int e = lost()) return e;
        if (!shares::goodNewName(name)) return EILSEQ;           // (as xsmb)
        const fs::path to = top_ / folder / name;
        std::error_code e;
        if (fs::exists(to, e)) return EEXIST;
        if (is_folder) { (void)fs::create_directory(to, e); return e.value(); }
        const fs::path part = to.parent_path() / ".freebsdx-00000000.part";
        uint64_t sent = 0;
        {
            std::ofstream f(part, std::ios::binary);
            if (!f) return EACCES;
            std::vector<uint8_t> b(256 * 1024);
            while (const size_t n = source(b.data(), b.size())) {
                f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(n));
                sent += n;
            }
        }
        if (sent == size) fs::rename(part, to, e);
        else { (void)fs::remove(part, e); return ECANCELED; }
        return e.value();
    }
    int remove(const std::string& path) {
        if (const int e = lost()) return e;
        if (path.empty()) return EPERM;
        std::error_code e;
        const auto n = fs::remove_all(top_ / path, e);
        return e ? e.value() : n ? 0 : ENOENT;
    }
    uint64_t space(const std::string&) {
        std::error_code e;
        const auto s = fs::space(top_, e);
        return e ? 0 : s.available;
    }

private:
    int lost() const { std::error_code e; return fs::exists(top_.string() + ".lost", e) ? ENOTCONN : 0; }
    static int of(const fs::path& p, Item& i) {
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) return errno;
        i = {p.filename().string(), S_ISDIR(st.st_mode), S_ISDIR(st.st_mode) ? 0 : static_cast<uint64_t>(st.st_size), st.st_mtime, p};
        return 0;
    }
    fs::path top_;
};

}  // namespace

int main() {
    Folder folder;
    const char* wire = std::getenv("FBX_FAKE_SHARES_WIRE");      // (as one of another day)
    return shares::run(0, folder, [](const shares::SignIn& in, Folder& f) { return f.connect(in); },
                       [](const shares::SignIn& in, Folder& f, std::vector<std::string>& out) { return f.folders(in, out); },
                       wire ? std::strtoull(wire, nullptr, 10) : mtpwire::kShareWire);
}
