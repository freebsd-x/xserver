#pragma once
// Starting up (roadmap 30), two parts.
//
// The report: how long each stage of a start took, in the session's log, so that a slower
// start is seen the day it happens; and, once after each boot, what the system started before
// the desktop and when (a gap between two of them is where the boot waited: 15 s for Wi-Fi on
// the iMac, 2027-01-01).
//
// Reading ahead: after a restart nothing the desktop needs is in memory, and on a hard disk
// each program, library and font is then fetched a piece at a time as it's first used (the
// sign-in screen took 12.8 s so, against 0.5 s). Which files those were is kept in a list;
// at the next start a helper thread reads them through, in that order, while the sign-in
// screen comes up and the password is typed. Programs, libraries and fonts only: nothing of
// the person's own.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <elf.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <libutil.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fbx::xserver::startup {

// ── The report ───────────────────────────────────────────────────────────────

inline std::string seconds(long ms) {
    char b[32];
    std::snprintf(b, sizeof b, "%ld.%ld s", ms / 1000, (ms % 1000) / 100);
    return b;
}

// The stages of one start, each with when it was first reached (ms from the program's start).
class Stages {
public:
    void reached(std::string_view stage, long ms) {
        for (const auto& [name, at] : stages_) if (name == stage) return;
        stages_.emplace_back(stage, ms);
    }
    [[nodiscard]] bool has(std::string_view stage) const {
        return std::ranges::any_of(stages_, [&](const auto& s) { return s.first == stage; });
    }
    // "graphics ready after 1.3 s, sign-in screen after 2.0 s, signed in after 9.5 s,
    // taskbar 1.2 s after that". (What comes after signing in is counted from there: how
    // long the password took isn't the desktop's.)
    [[nodiscard]] std::string line() const {
        std::string s;
        long signed_in = -1;
        for (const auto& [name, at] : stages_) {
            if (!s.empty()) s += ", ";
            s += name + (signed_in >= 0 ? " " + seconds(at - signed_in) + " after that" : " after " + seconds(at));
            if (name == "signed in") signed_in = at;
        }
        return s;
    }

private:
    std::vector<std::pair<std::string, long>> stages_;
};

// What the system started before the desktop: a program's name and how long after the kernel.
struct Earlier {
    std::string name;
    long after_s = 0;
    bool operator==(const Earlier&) const = default;
};

// The first of each name, in the order they started; the many after `most` aren't said.
inline std::vector<Earlier> firstOfEach(std::vector<Earlier> all, std::size_t most = 16) {
    std::ranges::stable_sort(all, {}, &Earlier::after_s);
    std::vector<Earlier> firsts;
    for (auto& e : all)
        if (firsts.size() < most && std::ranges::none_of(firsts, [&](const Earlier& f) { return f.name == e.name; }))
            firsts.push_back(std::move(e));
    return firsts;
}

inline std::string earlierLine(long desktop_after_s, const std::vector<Earlier>& earlier) {
    std::string s = "the desktop began " + std::to_string(desktop_after_s) + " s after the kernel";
    if (earlier.empty()) return s;
    s += "; started before it, in seconds after the kernel:";
    for (const Earlier& e : earlier) s += " " + e.name + " " + std::to_string(e.after_s) + ",";
    s.pop_back();
    return s;
}

// When the kernel started, by the clock; 0: not known.
inline time_t kernelStart() noexcept {
    timeval tv{};
    size_t n = sizeof tv;
    return ::sysctlbyname("kern.boottime", &tv, &n, nullptr, 0) == 0 ? tv.tv_sec : 0;
}

// The system's own programs (started by init, not the sign-in terminals) that began between
// the kernel and `until`.
inline std::vector<Earlier> startedBefore(time_t kernel, time_t until) noexcept {
    std::vector<Earlier> all;
    try {
        int count = 0;
        kinfo_proc* procs = ::kinfo_getallproc(&count);
        if (!procs) return all;
        // (A service kept running by daemon(8) is that one's child: it's the service that's named.)
        std::set<pid_t> keepers;
        for (int i = 0; i < count; ++i)
            if (procs[i].ki_ppid == 1 && std::string_view(procs[i].ki_comm) == "daemon") keepers.insert(procs[i].ki_pid);
        for (int i = 0; i < count; ++i) {
            const kinfo_proc& p = procs[i];
            const time_t at = p.ki_start.tv_sec;
            if ((p.ki_ppid != 1 && !keepers.contains(p.ki_ppid)) || keepers.contains(p.ki_pid)) continue;
            if ((p.ki_flag & P_KPROC) || at < kernel || at > until) continue;
            if (std::string_view(p.ki_comm) == "getty" || p.ki_pid == ::getpid()) continue;
            all.push_back({p.ki_comm, static_cast<long>(at - kernel)});
        }
        std::free(procs);
    } catch (...) {}
    return firstOfEach(std::move(all));
}

// ── Reading ahead ────────────────────────────────────────────────────────────

struct Listed {
    std::string path;
    int missed = 0;     // how many starts in a row didn't use it
    bool operator==(const Listed&) const = default;
};

inline constexpr int kForgotten = 3;                        // starts without it, and it's off the list
inline constexpr std::size_t kMostListed = 2000;
inline constexpr std::uint64_t kBiggest = 256ull << 20;     // a file of more isn't read ahead
inline constexpr std::uint64_t kMostRead = 1024ull << 20;   // nor more than this altogether

// One line each: the number of starts that missed it, a space, the path.
inline std::vector<Listed> parseList(std::string_view text) {
    std::vector<Listed> list;
    for (std::size_t at = 0; at < text.size() && list.size() < kMostListed;) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t space = line.find(' ');
        if (space == 0 || space == std::string_view::npos || space > 2) continue;
        int missed = 0;
        bool digits = true;
        for (char c : line.substr(0, space)) { digits = digits && c >= '0' && c <= '9'; missed = missed * 10 + (c - '0'); }
        const std::string_view path = line.substr(space + 1);
        if (!digits || path.empty() || path[0] != '/' || path.size() >= PATH_MAX) continue;
        list.push_back({std::string(path), missed});
    }
    return list;
}

inline std::string formatList(const std::vector<Listed>& list) {
    std::string s;
    for (const Listed& l : list) s += std::to_string(l.missed) + " " + l.path + "\n";
    return s;
}

// The list after a start that used `now` (in the order they were first needed): those first;
// then what earlier starts used and this one didn't, until it's been missed too often.
inline std::vector<Listed> merge(const std::vector<std::string>& now, const std::vector<Listed>& before) {
    std::vector<Listed> list;
    std::set<std::string> in;
    for (const std::string& p : now)
        if (list.size() < kMostListed && in.insert(p).second) list.push_back({p, 0});
    for (const Listed& b : before)
        if (list.size() < kMostListed && b.missed + 1 < kForgotten && in.insert(b.path).second)
            list.push_back({b.path, b.missed + 1});
    return list;
}

inline bool isFont(std::string_view path) {
    for (std::string_view ext : {".ttf", ".otf", ".ttc", ".TTF", ".OTF"})
        if (path.ends_with(ext)) return true;
    return path.find("/fontconfig/") != std::string_view::npos && path.find(".cache-") != std::string_view::npos;
}

// The programs, libraries and fonts a process has in its memory from files, in the order
// they're there. (Not what it only read, and nothing it has of the person's: a picture or a
// document it opened isn't a program or a font.)
inline std::vector<std::string> mappedBy(pid_t pid) noexcept {
    std::vector<std::string> files;
    try {
        int count = 0;
        kinfo_vmentry* maps = ::kinfo_getvmmap(pid, &count);
        if (!maps) return files;
        std::set<std::string> in;
        for (int i = 0; i < count; ++i) {
            const kinfo_vmentry& m = maps[i];
            if (m.kve_type != KVME_TYPE_VNODE || m.kve_path[0] != '/') continue;
            if (!(m.kve_protection & KVME_PROT_EXEC) && !isFont(m.kve_path)) continue;
            if (in.insert(m.kve_path).second) files.emplace_back(m.kve_path);
        }
        std::free(maps);
    } catch (...) {}
    return files;
}

// `of` and every process started by it, or by one of those: in the order they began.
inline std::vector<pid_t> withChildren(pid_t of) noexcept {
    std::vector<pid_t> family{of};
    try {
        int count = 0;
        kinfo_proc* procs = ::kinfo_getallproc(&count);
        if (!procs) return family;
        std::vector<const kinfo_proc*> by_start;
        for (int i = 0; i < count; ++i) by_start.push_back(&procs[i]);
        std::ranges::stable_sort(by_start, [](const kinfo_proc* a, const kinfo_proc* b) {
            return timercmp(&a->ki_start, &b->ki_start, <); });
        std::set<pid_t> in{of};
        for (bool more = true; more;) {         // (a child can have begun, by the clock, before its parent)
            more = false;
            for (const kinfo_proc* p : by_start)
                if (in.contains(p->ki_ppid) && in.insert(p->ki_pid).second) { family.push_back(p->ki_pid); more = true; }
        }
        std::free(procs);
    } catch (...) {}
    return family;
}

struct Read {
    int files = 0;
    std::uint64_t bytes = 0;
    bool operator==(const Read&) const = default;
};

// How much of a file, from its start, is used when it runs. A program or a library ends with
// what only a debugger reads, and there can be far more of that than of the program (123 of the
// desktop's own 128 MB): what's loaded comes before it. Any other file: all of it.
inline std::uint64_t neededOf(int fd, std::uint64_t size) noexcept {
    Elf64_Ehdr head;
    if (::pread(fd, &head, sizeof head, 0) != static_cast<ssize_t>(sizeof head) || !IS_ELF(head)
        || head.e_ident[EI_CLASS] != ELFCLASS64 || head.e_phentsize != sizeof(Elf64_Phdr)) return size;
    std::uint64_t end = 0;
    for (unsigned i = 0; i < head.e_phnum; ++i) {
        Elf64_Phdr part;
        if (head.e_phoff > size || ::pread(fd, &part, sizeof part, static_cast<off_t>(head.e_phoff + i * sizeof part)) != static_cast<ssize_t>(sizeof part)) return size;
        if (part.p_type != PT_LOAD) continue;
        if (part.p_offset > size || part.p_filesz > size - part.p_offset) return size;
        end = std::max<std::uint64_t>(end, part.p_offset + part.p_filesz);
    }
    return end ? end : size;
}

// Reads each file through, so that it's in memory when it's needed. Only files as they are
// (a pipe put in the list would be waited on for ever), none too big, and not too much in all.
inline Read readAhead(const std::vector<Listed>& list, const std::atomic<bool>& stop,
                      std::uint64_t biggest = kBiggest, std::uint64_t most = kMostRead) noexcept {
    Read read;
    try {
        std::vector<char> piece(1u << 20);
        for (const Listed& l : list) {
            if (stop.load() || read.bytes >= most) break;
            const int fd = ::open(l.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) continue;
            struct stat st{};
            const bool plain = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
            const std::uint64_t needed = plain ? neededOf(fd, static_cast<std::uint64_t>(st.st_size)) : 0;
            if (plain && needed <= biggest) {
                std::uint64_t got = 0;
                for (ssize_t n; !stop.load() && got < needed
                     && (n = ::read(fd, piece.data(), static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), needed - got)))) > 0;)
                    got += static_cast<std::uint64_t>(n);
                if (got) { ++read.files; read.bytes += got; }
            }
            ::close(fd);
        }
    } catch (...) {}
    return read;
}

inline std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

// The list is written beside itself and put in place whole: a start that's cut short leaves
// the one before.
inline bool writeList(const std::string& path, const std::vector<Listed>& list) noexcept {
    try {
        const std::string tmp = path + ".new";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f << formatList(list);
            if (!f.flush()) { ::unlink(tmp.c_str()); return false; }
        }
        if (::rename(tmp.c_str(), path.c_str()) == 0) return true;
        ::unlink(tmp.c_str());
    } catch (...) {}
    return false;
}

// What `of` and the programs it started have in use now, added to what this start has used
// (`seen`), and the list written for the next start. How many files this start has used.
inline std::size_t record(const std::string& path, pid_t of, std::vector<std::string>& seen) noexcept {
    try {
        std::set<std::string> in(seen.begin(), seen.end());
        for (pid_t pid : withChildren(of))
            for (std::string& f : mappedBy(pid))
                if (in.insert(f).second) seen.push_back(std::move(f));
        if (seen.empty()) return 0;
        (void)writeList(path, merge(seen, parseList(slurp(path))));
    } catch (...) {}
    return seen.size();
}

}  // namespace fbx::xserver::startup
