#pragma once

// Recovery copies a person's files to a USB stick: when the system can't be mended, or before
// it's erased. Root does it, from a disk that may be damaged to a stick that may be anyone's,
// so: the disk is only read; everything goes into a folder made here and now, reached by open
// folders and never by a path, and no link is followed on either side; a file that can't be
// read, or that the stick's file system can't hold, is left out, said so and counted, and the
// rest goes on.

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver::recovery {

struct Copied {
    enum class End : uint8_t { Done, Full, Gone, Stopped };     // Gone: the stick can't be written to (any more)
    End end = End::Done;
    uint64_t files = 0, bytes = 0, missed = 0;
};

// The name a stick with FAT on it takes, where the one there was is refused.
inline std::string fitName(std::string_view n) {
    std::string s(n);
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos) c = '_';
    while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.back() = '_';
    return s;
}

class HomeCopy {
public:
    std::function<bool()> stopped = [] { return false; };
    std::function<void(int)> percent = [](int) {};
    std::function<void(const std::string&)> log = [](const std::string&) {};

    // How much room it takes, about: whole blocks, and something for each name.
    uint64_t room(int from) { uint64_t n = 0; walk(from, 0, n); return n; }

    // What's in `from` into the new folder `name` on the stick (`to`: its top folder), `all` as room() said.
    Copied copy(int from, int to, const std::string& name, uint64_t all) {
        done_ = {};
        all_ = std::max<uint64_t>(all, 1);
        so_far_ = 0;
        shown_ = -1;
        if (::mkdirat(to, name.c_str(), 0700) != 0) { trouble(name, errno); done_.end = done_.end == Copied::End::Full ? Copied::End::Full : Copied::End::Gone; return done_; }
        const Fd made{::openat(to, name.c_str(), kFolder)};
        if (made.fd < 0) { done_.end = Copied::End::Gone; return done_; }
        folder(from, made.fd, "", 0);
        like(from, made.fd);
        return done_;
    }

private:
    static constexpr int kFolder = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    static constexpr int kDeep = 200;                          // (two open folders a level)
    struct Fd {
        int fd;
        explicit Fd(int f) : fd(f) {}
        ~Fd() { if (fd >= 0) ::close(fd); }
        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
    };

    static bool names(int at, std::vector<std::string>& out) {
        const int own = ::openat(at, ".", kFolder);
        DIR* const d = own < 0 ? nullptr : ::fdopendir(own);
        if (!d) { if (own >= 0) ::close(own); return false; }
        errno = 0;
        while (const dirent* e = ::readdir(d)) {
            const std::string_view n = e->d_name;
            if (n != "." && n != "..") out.emplace_back(n);
        }
        const bool whole = errno == 0;
        ::closedir(d);
        std::ranges::sort(out);
        return whole;
    }
    // (What programs keep to be quicker, and make again.)
    static bool leftOut(const std::string& name, int depth) { return depth == 0 && name == ".cache"; }

    void walk(int at, int depth, uint64_t& n) {
        std::vector<std::string> all;
        (void)names(at, all);
        for (const auto& name : all) {
            struct stat st{};
            if (stopped() || leftOut(name, depth) || ::fstatat(at, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            if (S_ISREG(st.st_mode)) n += (static_cast<uint64_t>(st.st_size) + 4095) / 4096 * 4096 + 128;
            if (!S_ISDIR(st.st_mode) || depth >= kDeep) continue;
            n += 4096;
            if (const Fd in{::openat(at, name.c_str(), kFolder)}; in.fd >= 0) walk(in.fd, depth + 1, n);
        }
    }

    // One that couldn't be written, and whether that ends it all.
    void trouble(const std::string& path, int why) {
        if (why == ENOSPC || why == EDQUOT) done_.end = Copied::End::Full;
        else if (why == EIO || why == ENXIO || why == ENODEV || why == EROFS) done_.end = Copied::End::Gone;
        else miss(path, why);
    }
    void miss(const std::string& path, int why) { ++done_.missed; log("not copied: " + path + " (" + std::strerror(why) + ")"); }
    bool over() {
        if (done_.end == Copied::End::Done && stopped()) done_.end = Copied::End::Stopped;
        return done_.end != Copied::End::Done;
    }
    static void like(int from, int to) {                       // whose, when and for whom (FAT keeps only when)
        struct stat st{};
        if (::fstat(from, &st) != 0) return;
        (void)::fchown(to, st.st_uid, st.st_gid);
        (void)::fchmod(to, (st.st_mode & 0777) | (S_ISDIR(st.st_mode) ? 0700 : 0600));      // (never setuid)
        const timespec when[2] = {st.st_atim, st.st_mtim};
        (void)::futimens(to, when);
    }

    // Made under its own name; under one the stick takes, where it doesn't take that; and beside
    // one that's there already (to FAT, "a" and "A" are the same).
    int made(int to, const std::string& name, bool dir, std::string& as) {
        const auto make = [&](const std::string& n) {
            if (dir) return ::mkdirat(to, n.c_str(), 0700) == 0 ? ::openat(to, n.c_str(), kFolder) : -1;
            return ::openat(to, n.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        };
        as = name;
        int fd = make(as);
        if (fd < 0 && errno == EINVAL) fd = make(as = fitName(name));
        const std::string first = as;
        for (int i = 2; fd < 0 && errno == EEXIST && i < 100; ++i) fd = make(as = first + " (" + std::to_string(i) + ")");
        return fd;
    }

    void folder(int from, int to, const std::string& path, int depth) {
        std::vector<std::string> all;
        if (!names(from, all)) miss(path + "/", errno ? errno : EIO);
        for (const auto& name : all) {
            if (over()) return;
            if (leftOut(name, depth)) continue;
            const std::string where = path.empty() ? name : path + "/" + name;
            struct stat st{};
            if (::fstatat(from, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) { miss(where, errno); continue; }
            if (S_ISDIR(st.st_mode)) {
                if (depth >= kDeep) { miss(where, ELOOP); continue; }
                const Fd in{::openat(from, name.c_str(), kFolder)};
                if (in.fd < 0) { miss(where, errno); continue; }
                std::string as;
                const Fd out{made(to, name, true, as)};
                if (out.fd < 0) { trouble(where, errno); continue; }
                count(4096);
                folder(in.fd, out.fd, where, depth + 1);
                like(in.fd, out.fd);
            } else if (S_ISREG(st.st_mode)) file(from, to, name, where);
            else if (S_ISLNK(st.st_mode)) link(from, to, name, where);
            // (Sockets and pipes are a running program's.)
        }
    }
    void link(int from, int to, const std::string& name, const std::string& where) {
        char to_what[4096];
        const ssize_t n = ::readlinkat(from, name.c_str(), to_what, sizeof(to_what) - 1);
        if (n <= 0) return;
        to_what[n] = '\0';
        if (::symlinkat(to_what, to, name.c_str()) != 0) log("a link, which the stick can't hold: " + where);
    }
    void file(int from, int to, const std::string& name, const std::string& where) {
        const Fd in{::openat(from, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        if (in.fd < 0) { miss(where, errno); return; }
        std::string as;
        const Fd out{made(to, name, false, as)};
        if (out.fd < 0) { trouble(where, errno); return; }
        const auto drop = [&] { (void)::unlinkat(to, as.c_str(), 0); };      // (half a file would look like one)
        buf_.resize(1 << 20);
        uint64_t wrote = 0;
        for (;;) {
            if (over()) { drop(); return; }
            const ssize_t n = ::read(in.fd, buf_.data(), buf_.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { const int why = errno; drop(); miss(where, why); return; }        // (the disk's damage: the rest may be fine)
            if (n == 0) break;
            for (ssize_t at = 0; at < n;) {
                const ssize_t k = ::write(out.fd, buf_.data() + at, static_cast<size_t>(n - at));
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) { const int why = k < 0 ? errno : ENOSPC; drop(); trouble(where, why); return; }
                at += k;
            }
            wrote += static_cast<uint64_t>(n);
            count(static_cast<uint64_t>(n));
        }
        like(in.fd, out.fd);
        ++done_.files;
        done_.bytes += wrote;
    }
    void count(uint64_t n) {
        so_far_ += n;
        const int p = static_cast<int>(std::min<uint64_t>(99, so_far_ * 100 / all_));
        if (p != shown_) percent(shown_ = p);
    }

    Copied done_;
    uint64_t all_ = 1, so_far_ = 0;
    int shown_ = -1;
    std::vector<char> buf_;
};

}  // namespace fbx::xserver::recovery
