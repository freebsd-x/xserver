#pragma once

// The folders other computers share (SMB) that Files shows under Network: a list the user
// adds to, kept in the desktop's folder ("shares"), and the ones that are open (media_ops.h).
// A password is used to open one, and kept only if that was asked for: in the keychain
// (keychain_store.h), never in the list, and never given back to an app.

#include "xserver/media_ops.h"

#include <string>
#include <vector>

namespace fbx::xserver::netshares {

struct Saved {
    std::string computer, folder, user;
    std::string path;                                            // where it's open; empty: it isn't
    bool        kept = false;                                    // its password is in the keychain
    [[nodiscard]] std::string name() const { return folder + " (" + computer + ")"; }
};

std::vector<Saved> list();                                       // by name; what was lost is closed
// 0 (and it's in the list), or an errno: openText says it.
// A password that's kept, or to be, takes the keychain: if that can't be used yet, one of
// shared::kShareKeychain… and nothing was opened. Kept no more: kShareNotKept.
struct Password {
    bool use_kept = false;                                       // the one that's kept, not the share's own
    bool keep = false;                                           // keep it, once it has opened the folder
    std::string keychain{};                                      // the keychain's, if it's to be unlocked with it
};
int  open(const mediaops::Share& share, std::string& path, const Password& how = {});
int  close(const std::string& path);
int  forget(const std::string& computer, const std::string& folder);
int  forgetPassword(const std::string& computer, const std::string& folder);
bool owns(const std::string& path);
std::string openText(int e);

inline constexpr size_t kMost = 64;                              // in the list
void setFile(std::string path);                                  // for tests

}  // namespace fbx::xserver::netshares
