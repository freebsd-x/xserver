#pragma once

#include "shared/app_data.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>

// Tiny persistence helpers shared by the simple toggle services (AirplaneMode,
// DataSaver, DoNotDisturb, NightLight): each stores its state as whitespace-
// separated ints in the desktop folder (shared/app_data.h), as <name>. (Until
// 2026-12, ~/.freebsdx-<name>: moved there the first time it's asked for.)
namespace fbx::xserver::toggle {

inline std::string path(const char* name) {
    namespace appdata = fbx::shared::appdata;
    const std::string now = appdata::desktop(name), was = appdata::home() + "/.freebsdx-" + name;
    if (std::FILE* f = std::fopen(now.c_str(), "r")) std::fclose(f);
    else (void)std::rename(was.c_str(), now.c_str());          // (nothing there: not moved)
    return now;
}

// Load up to N ints from the file into out[]; missing values keep their defaults.
inline void loadInts(const char* name, uint32_t* out, int n) {
    std::ifstream f(path(name));
    for (int i = 0; i < n && (f >> out[i]); ++i) {}
}

// Written beside it and renamed over it: a full disk left the file empty, and what was on
// (remote desktop's "require encryption" too) came back off at the next start. false: not
// kept, and what was kept before still is.
inline bool saveInts(const char* name, const uint32_t* v, int n) {
    static std::mutex one;                   // (two at once would write the same file beside it)
    const std::lock_guard lk(one);
    const std::string to = path(name), next = to + ".new";
    {
        std::ofstream f(next, std::ios::trunc);
        for (int i = 0; i < n; ++i) f << v[i] << (i + 1 < n ? ' ' : '\n');
        f.close();
        if (!f.fail() && std::rename(next.c_str(), to.c_str()) == 0) return true;
    }
    (void)std::remove(next.c_str());
    return false;
}

}  // namespace fbx::xserver::toggle
