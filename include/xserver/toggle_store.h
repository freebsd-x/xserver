#pragma once

#include "shared/app_data.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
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

inline void saveInts(const char* name, const uint32_t* v, int n) {
    std::ofstream f(path(name));
    for (int i = 0; i < n; ++i) f << v[i] << (i + 1 < n ? ' ' : '\n');
}

}  // namespace fbx::xserver::toggle
