#pragma once

#include "xserver/unique_fd.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

// What the Files app does to files, done for it outside its sandbox. The rules:
//   - only inside the areas given (the home folder, /tmp, mounted drives), whatever
//     links say: a folder is resolved, then opened beneath its area, and everything
//     in it is named relative to that open folder;
//   - nothing is overwritten. What's replaced goes to the Trash first;
//   - a copy is made under a hidden name and takes its own when it's whole, so a
//     stopped or failed one leaves nothing half done;
//   - only emptying the Trash deletes for good (and a move to another drive, the
//     files it has copied and that haven't changed since);
//   - undoing follows the same rules: what was copied goes to the Trash, and what
//     has changed since, or whose place is taken, stays as it is.
// No desktop in here, so it can be tested on throwaway folders.
namespace fbx::xserver::fileops {

struct Area {
    std::string path;          // resolved
    bool        writable = true;
    std::string only;          // of a list of snapshots: what may be seen in each ("/me"; "": all)
};

struct Dir {
    UniqueFd    fd;
    std::string path;          // resolved
    std::string area;
    bool        writable = false;
    dev_t       dev = 0;
};

class Areas {
public:
    // `home` first: its Trash is the one for everything on the same file system.
    Areas(std::string home, std::vector<Area> others);
    // The folder at `path`, if it's in an area (one that can be changed, for `write`);
    // else its fd is invalid and `error` says why.
    [[nodiscard]] Dir open(const std::string& path, bool write, int& error) const;
    // Is `path` in an area at all? (Not: whether it may be read there.)
    [[nodiscard]] bool covers(const std::string& path) const;
    [[nodiscard]] const std::string& home() const noexcept { return home_; }
    [[nodiscard]] const std::vector<Area>& all() const noexcept { return areas_; }
private:
    [[nodiscard]] const Area* innermost(const std::string& at) const;
    std::string home_;
    std::vector<Area> areas_;
};

// The user's, as they are now: home, /tmp, what's mounted in /media, the snapshots. And for
// one who administers the computer, the rest of it, only to be read (`everything`).
[[nodiscard]] Areas usersAreas(bool everything);
[[nodiscard]] Areas usersAreas();
// Does this desktop's user administer the computer (in the group wheel, or root)?
[[nodiscard]] bool administers();
struct Drive { std::string name, path; bool writable = true; };
[[nodiscard]] std::vector<Drive> drives();   // (not one that was pulled out)
void setTestDrives(std::vector<Drive> made_up);      // a headless test's, next to the real ones

enum class Kind : uint8_t { File = 0, Folder = 1, Other = 2 };
struct Entry {
    std::string name;          // as shown: in the Trash, what it was called
    Kind        kind = Kind::File;
    bool        link = false;
    int64_t     size = 0, mtime = 0;
    std::string path;          // in the Trash only: where it is now
    std::string origin;        //   and where it was
};

// The folder's entries, folders first, by name; those whose name starts with a dot only
// if `hidden`. 0 or an errno.
int list(const Areas& areas, const std::string& path, std::vector<Entry>& out, bool hidden = false);
// What's in the Trash, of every drive, the latest first.
int listTrash(const Areas& areas, std::vector<Entry>& out);

// One thing that was done, so it can be undone: what's at `to` now, and where it was.
struct Change {
    enum class What : uint8_t { Renamed, Made, Copied, Moved, Trashed };
    What        what = What::Renamed;
    bool        aside = false;          // Trashed to make room for the next
    std::string from, to;               // (Made: no `from`)
    dev_t       dev = 0;
    ino_t       ino = 0;
    off_t       size = 0;
    timespec    mtime{};
    timespec    when{};                 // when it was done
};

// What was done is added to `done` (nothing, if there was nothing to do).
int rename(const Areas& areas, const std::string& item, const std::string& name, std::vector<Change>* done = nullptr);
// `name` comes back as the one it got ("New Folder (2)").
int makeFolder(const Areas& areas, const std::string& parent, std::string& name, std::vector<Change>* done = nullptr);
// An empty file (the desktop's "New Text Document"): `name` comes back as the one it got
// ("New Text Document (2).txt"). Not undone.
int makeFile(const Areas& areas, const std::string& parent, std::string& name);
// What's in a PNG or JPEG in an area, to show a small picture of it: at most kMostPicture
// bytes, a file of its own (not a link), with a picture's first bytes. 0 or an errno.
constexpr off_t kMostPicture = 16 << 20;
int readPicture(const Areas& areas, const std::string& path, std::string& bytes);

struct Progress {
    uint64_t    bytes = 0, total = 0;
    uint32_t    item = 0, items = 0;
    std::string name;
};
enum class Choice : uint32_t { Replace = 1, KeepBoth = 2, Skip = 3, Stop = 4 };
struct Hooks {
    std::function<void(const Progress&)> progress;
    // That name is taken (by a folder?). Not set: Skip.
    std::function<Choice(const std::string& name, bool folder)> ask;
    const std::atomic<bool>* stop = nullptr;
};
struct Outcome {
    uint32_t    done = 0, skipped = 0, failed = 0;
    bool        stopped = false;
    bool        more = false;  // emptyTrash: something that wasn't to go is still there
    std::string failed_name{}; // the first
    int         error = 0;
    std::vector<Change> changes{}; // in the order they were made
};

Outcome copy(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks);
Outcome move(const Areas& areas, const std::vector<std::string>& items, const std::string& folder, const Hooks& hooks);
Outcome trash(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks);
// `items`: Entry::path of listTrash.
Outcome restore(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks);
// `only`: of what's there, just these (Entry::path); without, all of it.
Outcome emptyTrash(const Areas& areas, const Hooks& hooks, const std::vector<std::string>* only = nullptr);
// Deleted for good, with all that's in them (Shift+Delete): nothing to undo.
Outcome erase(const Areas& areas, const std::vector<std::string>& items, const Hooks& hooks);
// Undoes `changes`, the last first, and takes out of them those it has undone.
Outcome undo(const Areas& areas, std::vector<Change>& changes, const Hooks& hooks);

// Things being made, out of sight in the folder they're for: a hidden folder in it.
struct Staging {
    Dir         to;
    std::string name;
    UniqueFd    fd;
};
int stage(const Areas& areas, const std::string& folder, Staging& out);
// What's in it takes its place, each by its name (or, `as` given, the folder itself by that
// one); what has that name already is asked about. Undone like a copy.
Outcome land(const Areas& areas, Staging& staging, const std::string& as, const Hooks& hooks);
// Away with what's left of it.
void drop(Staging& staging);

// An errno, in words; and a whole outcome ("3 items copied", "1 couldn't be moved…").
[[nodiscard]] std::string errorText(int error);
enum class Verb : uint32_t { Copy = 1, Move = 2, Trash = 3, Restore = 4, Empty = 5, Undo = 6, Erase = 9 };
[[nodiscard]] std::string say(Verb verb, const Outcome& o);
// Of an undo; `what`: the kind of the changes there were.
[[nodiscard]] std::string sayUndone(Change::What what, const Outcome& o);

// For the tests.
[[nodiscard]] bool goodName(const std::string& name) noexcept;
[[nodiscard]] std::string numbered(const std::string& name, unsigned n, bool folder);
[[nodiscard]] std::string percentEncode(const std::string& s);
[[nodiscard]] std::string percentDecode(const std::string& s);

}  // namespace fbx::xserver::fileops
