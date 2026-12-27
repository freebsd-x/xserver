#pragma once

// Phones and cameras in Files: each one that's open is a folder of its own, /media/<its
// name>, that isn't on disk. What's asked of a path in it goes to its xmtp (mtp_wire.h),
// which talks to the device; nothing here reads what the device says but through it.
//
// Copies follow file_ops' rules where they land here: under a hidden name until whole,
// nothing overwritten (what's replaced goes to the Trash here, a phone's too), what's moved
// from a phone is deleted there only once it's on the disk here, and what's moved to one
// goes to the Trash here once it's there. On the phone there's no Trash: what's deleted
// there is gone (Files says so before).

#include "xserver/file_ops.h"

#include <string>
#include <vector>

namespace fbx::xserver::mediaops {

// One that's opened: xmtp started (`how`: {"usb", "1.8"}, or a test's {"fake", folder}) and
// shown at `root`. 0; ENXIO if it shows nothing (a phone that's locked, or not set to File
// transfer); else an errno.
int open(const std::string& root, const std::vector<std::string>& how);
// The same for a folder another computer shares (SMB 2 and 3), through xsmb. Besides the
// errnos of the network: EINVAL (a name that can't be one), EACCES (the name or the password
// isn't right, or the folder isn't for them), ENOENT (no such folder there), ENOTSUP (no xsmb:
// it isn't installed). What's asked of it once the connection is lost: ENOTCONN.
struct Share {
    std::string computer, folder, user, password;                // user "WORK\\name": in a domain; "": as a guest
    uint16_t    port = 445;
    std::string address{};                                       // where the computer is, if its name can't be looked up
};
int openShare(const std::string& root, const Share& share);
// The folders a computer shares (`share.folder` isn't used), by name; not the hidden ones, whose
// names end in "$".
int shareFolders(const Share& share, std::vector<std::string>& out);
void close(const std::string& root);
void closeAll();
// It isn't open, or doesn't answer any more (the next ask of it would say so).
bool lost(const std::string& root);

[[nodiscard]] bool owns(const std::string& path);           // in an open one (or its top)
[[nodiscard]] bool anyOwned(const std::vector<std::string>& paths);

int list(const std::string& path, std::vector<fileops::Entry>& out, bool hidden);
int makeFolder(const std::string& parent, std::string& name);
int readPicture(const std::string& path, std::string& bytes);
[[nodiscard]] uint64_t space(const std::string& path);      // free bytes there (0: not known)
// A copy here of a file on one, to open it with: in ~/.cache/freebsdx/devices. One that's
// there already and differs goes to Downloads, as `kept` says ("": there was none): it may
// have been changed here.
int fetch(const std::string& path, std::string& local, std::string& kept);

// To one, from one, or (`move`) and then the originals: here, to the Trash; there, deleted.
fileops::Outcome copy(const fileops::Areas& areas, const std::vector<std::string>& items, const std::string& folder,
                      const fileops::Hooks& hooks, bool move);
// Deleted from the device, for good.
fileops::Outcome remove(const std::vector<std::string>& items, const fileops::Hooks& hooks);
[[nodiscard]] std::string sayRemoved(const fileops::Outcome& o);

void setProgram(std::string path);                          // xmtp, for tests
void setShareProgram(std::string path);                     // xsmb
bool canOpenShares();                                      // whether there's an xsmb

}  // namespace fbx::xserver::mediaops
