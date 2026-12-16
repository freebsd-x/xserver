#pragma once
// Archives, under the rules of file_ops.h. Reading one is left to xarchive, a program in a
// sandbox; here what it says is checked, and everything lands in a hidden folder first. It
// takes its place only when it's all there: stopped, damaged or with the wrong password,
// it leaves nothing. Nothing in an archive can name a place outside that folder.

#include "xserver/file_ops.h"

#include <string>
#include <vector>

namespace fbx::xserver::archiveops {

struct Entry {
    std::string   path;                 // "a/b", no "..", in UTF-8
    fileops::Kind kind = fileops::Kind::File;
    bool          link = false, encrypted = false;
    int64_t       size = 0, mtime = 0;
};

// 0 or an errno: ENEEDAUTH, EAUTH (the password), EBADMSG (damaged), EFTYPE (no archive).
int list(const fileops::Areas& areas, const std::string& archive, const std::string& password, std::vector<Entry>& out);

// Into `folder`: all of it, in a folder named after it unless it's one thing already; or just
// the `wanted` entries, each by its own name.
fileops::Outcome unpack(const fileops::Areas& areas, const std::string& archive, const std::string& folder, const std::string& password,
                        const std::vector<std::string>& wanted, const fileops::Hooks& hooks);

// A new one of the items. What it is goes by the end of its name: .zip, .tar, .tar.gz,
// .tar.xz, .tar.zst, .tar.bz2 (and .tgz, .txz).
fileops::Outcome pack(const fileops::Areas& areas, const std::string& archive, const std::vector<std::string>& items, const fileops::Hooks& hooks);

[[nodiscard]] std::string errorText(int error);
[[nodiscard]] std::string say(bool packing, const fileops::Outcome& o);

// "photos.tar.gz" → "photos"; and whether it can be made.
[[nodiscard]] std::string baseOf(const std::string& name);
[[nodiscard]] bool canPack(const std::string& name);

// For the tests: where xarchive is (else beside this program, or installed).
void setReader(std::string path);

}  // namespace fbx::xserver::archiveops
