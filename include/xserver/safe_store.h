#pragma once
// The user's own data on disk. A new version is written completely, beside the old one
// and onto the disk, before it takes the old one's place: whatever happens meanwhile, one
// of the two is there whole. On a thread of its own, as waiting for a disk would hold up
// the screen.

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace fbx::xserver::safestore {

// Done (on that thread) with whether it's on the disk. Of several waiting for one file
// only the last is written, and answers for them all.
void write(std::string path, std::string content, std::function<void(bool ok)> done = {});
void remove(std::string path, std::function<void(bool ok)> done = {});
// Wait until everything asked for so far is done. False if that takes longer than this.
bool flush(int milliseconds);

// ~/.freebsdx, made if it isn't there.
std::string folder();   // the desktop's own folder (each app's: shared/app_data.h)

// What's kept in `path`. If it isn't there yet but `old_path` (an earlier version's file)
// is, that one's text goes through `convert` and is saved to `path`; the old file stays.
// Nullopt: there's something, but it can't be read. Nothing must be saved over it.
std::optional<std::string> load(const std::string& path, const std::string& old_path,
                                const std::function<std::string(const std::string&)>& convert);

// One line of the earlier files: fields between '|', with "\|", "\n" and "\\" in them.
std::vector<std::string> oldFields(const std::string& line);

}  // namespace fbx::xserver::safestore
