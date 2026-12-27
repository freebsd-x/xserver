#pragma once

// The folders other computers share (SMB) that Files shows under Network: a list the user
// adds to, kept in the desktop's folder ("shares"), and the ones that are open (media_ops.h).
// A password is used to open one and kept nowhere.

#include "xserver/media_ops.h"

#include <string>
#include <vector>

namespace fbx::xserver::netshares {

struct Saved {
    std::string computer, folder, user;
    std::string path;                                            // where it's open; empty: it isn't
    [[nodiscard]] std::string name() const { return folder + " (" + computer + ")"; }
};

std::vector<Saved> list();                                       // by name; what was lost is closed
// 0 (and it's in the list), or an errno: openText says it.
int  open(const mediaops::Share& share, std::string& path);
int  close(const std::string& path);
int  forget(const std::string& computer, const std::string& folder);
bool owns(const std::string& path);
std::string openText(int e);

inline constexpr size_t kMost = 64;                              // in the list
void setFile(std::string path);                                  // for tests

}  // namespace fbx::xserver::netshares
