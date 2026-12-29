#pragma once
// Short of memory, the system drops what can be read from disk again: first the code of a
// program that's been idle. The desktop then stood still for up to a second, on a mechanical
// disk, as it read its own code back. What it uses is touched now and again, so it's kept.
// (Locking it in memory is more than an ordinary user may.)
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <link.h>
#include <map>
#include <pthread.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fbx::xserver {

class WarmPages {
public:
    static constexpr size_t kMost = 64u << 20;               // bytes kept at most
    static constexpr std::chrono::seconds kEvery{10};

    // The pages of [at, at + size) seen in use, now or before, are touched. How many there are.
    size_t keep(const void* at, size_t size) {
        const size_t page = static_cast<size_t>(::getpagesize());
        const auto first = reinterpret_cast<uintptr_t>(at) & ~(page - 1);
        const size_t pages = (reinterpret_cast<uintptr_t>(at) + size - first + page - 1) / page;
        if (size == 0) return 0;
        std::vector<char> now(pages);
        if (::mincore(reinterpret_cast<const void*>(first), pages * page, now.data()) != 0) return 0;
        auto& used = used_[first];
        used.resize(pages);
        size_t kept = 0;
        for (size_t i = 0; i < pages; ++i) {
            if (!used[i] && !(now[i] & MINCORE_INCORE)) continue;
            if (!used[i] && total_ >= kMost / page) continue;
            if (!used[i]) { used[i] = true; ++total_; }
            (void)*reinterpret_cast<const volatile char*>(first + i * page);
            ++kept;
        }
        return kept;
    }

    // The program's own code and its libraries', as they're loaded now.
    size_t keepCode() {
        struct Round { WarmPages* self; size_t kept; } round{this, 0};
        // (None is unloaded while this looks.)
        (void)::dl_iterate_phdr([](dl_phdr_info* lib, size_t, void* to) {
            auto& r = *static_cast<Round*>(to);
            for (int i = 0; i < lib->dlpi_phnum; ++i) {
                const auto& p = lib->dlpi_phdr[i];
                if (p.p_type != PT_LOAD || !(p.p_flags & PF_R) || (p.p_flags & PF_W)) continue;
                r.kept += r.self->keep(reinterpret_cast<const void*>(lib->dlpi_addr + p.p_vaddr), p.p_filesz);
            }
            return 0;
        }, &round);
        return round.kept;
    }

    // From now on, on a thread of its own: a page that's gone after all is waited for there.
    static void start() {
        sigset_t all, was;
        sigfillset(&all);
        (void)::pthread_sigmask(SIG_SETMASK, &all, &was);        // (signals are the others')
        std::thread([] {
            WarmPages w;
            while (true) {
                (void)w.keepCode();
                std::this_thread::sleep_for(kEvery);
            }
        }).detach();
        (void)::pthread_sigmask(SIG_SETMASK, &was, nullptr);
    }

private:
    std::map<uintptr_t, std::vector<bool>> used_;
    size_t total_ = 0;
};

}  // namespace fbx::xserver
