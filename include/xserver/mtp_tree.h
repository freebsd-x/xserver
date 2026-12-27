#pragma once

// A phone's or camera's files as folders and paths, over a Session: its top is a folder
// for each storage; under it, what the device says is in each. A device's names are its
// own: ones that couldn't be a file's name here ("a/b", "..") are changed, and two of the
// same name in one folder become "name" and "name (2)", the same way each time.
//
// Each call returns 0 or an errno.

#include "xserver/mtp_session.h"

#include <map>
#include <set>

namespace fbx::xserver::mtp {

struct Item {
    std::string name;
    bool        folder = false;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    uint32_t    storage = 0, handle = 0;   // (handle 0: a storage's top)
};

// A device's answer, as an errno.
inline int errnoOf(int rc) {
    if (rc == 0) return 0;
    if (rc < 0) return rc == -ECANCELED ? ECANCELED : EIO;
    switch (rc) {
    case ptp::StoreFull: return ENOSPC;
    case ptp::ObjectWriteProtected: case ptp::StoreReadOnly: return EROFS;
    case ptp::AccessDenied: return EACCES;
    case ptp::InvalidObjectHandle: case ptp::InvalidParentObject: case ptp::InvalidStorageId: return ENOENT;
    case ptp::DeviceBusy: return EBUSY;
    case ptp::NotSupported: return ENOTSUP;
    case ptp::StoreNotAvailable: case ptp::SessionNotOpen: return ENXIO;
    default: return EIO;
    }
}

// What may be a name here: no "/", no control characters, not "", "." or "..".
inline std::string fileName(const std::string& s) {
    std::string out;
    for (char c : s) out += (c == '/' || static_cast<unsigned char>(c) < 0x20 || c == 0x7F) ? '_' : c;
    if (out.empty() || out == "." || out == "..") out = "_" + out;
    return out;
}

class Tree {
public:
    using Item = mtp::Item;
    explicit Tree(Session& s) : s_(s) {}

    int list(const std::string& path, std::vector<Item>& out) {
        Item at;
        if (const int e = find(path, at)) return e;
        if (!at.folder) return ENOTDIR;
        return children(path, at, out, true);
    }
    int get(const std::string& path, Item& item) { return find(path, item); }
    int download(const Item& file, const std::function<bool(const uint8_t*, size_t)>& sink) {
        if (file.folder) return EISDIR;
        return errnoOf(s_.download(file.handle, sink));
    }
    // A new file or folder in `folder`; a name that's taken: EEXIST.
    int make(const std::string& folder, const std::string& name, bool is_folder, uint64_t size,
             const std::function<size_t(uint8_t*, size_t)>& source) {
        if (fileName(name) != name) return EINVAL;
        Item at;
        if (const int e = find(folder, at)) return e;
        if (!at.folder) return ENOTDIR;
        if (folder.empty()) return EROFS;                                  // (the storages are the device's)
        std::vector<Item> in;
        if (const int e = children(folder, at, in, true)) return e;
        for (const auto& i : in) if (i.name == name) return EEXIST;
        uint32_t made = 0;
        const int rc = is_folder ? s_.makeFolder(at.storage, at.handle, name, made)
                                 : s_.upload(at.storage, at.handle, name, size, source, made);
        forget(folder);
        if (rc != 0 && made != 0) (void)s_.remove(made);                  // (half a file: not left there)
        return errnoOf(rc);
    }
    int remove(const std::string& path) {
        Item at;
        if (const int e = find(path, at)) return e;
        if (at.handle == 0) return EROFS;
        const int rc = s_.remove(at.handle);
        forget(parentOf(path));
        forget(path);
        return errnoOf(rc);
    }
    // Free space where `path` is (0: not known).
    uint64_t space(const std::string& path) {
        Item at;
        if (find(path, at) || at.storage == 0) return 0;
        ptp::StorageInfo si;
        return s_.storage(at.storage, si) == 0 ? si.free : 0;
    }
    // How many storages it shows (0: a phone that's locked, or not set to File transfer).
    int storages(size_t& n) {
        std::vector<Item> top;
        if (const int e = children("", Item{"", true}, top, true)) return e;
        n = top.size();
        return 0;
    }

    static std::string parentOf(const std::string& path) {
        const size_t at = path.rfind('/');
        return at == std::string::npos ? std::string{} : path.substr(0, at);
    }

private:
    int find(const std::string& path, Item& out) {
        if (path.empty()) { out = Item{"", true}; return 0; }
        if (path.front() == '/' || path.back() == '/' || path.find("//") != std::string::npos) return EINVAL;
        Item at{"", true};
        std::string so_far;
        for (size_t from = 0; from <= path.size();) {
            size_t end = path.find('/', from);
            if (end == std::string::npos) end = path.size();
            const std::string name = path.substr(from, end - from);
            std::vector<Item> in;
            if (const int e = children(so_far, at, in, false)) return e;
            const auto it = std::find_if(in.begin(), in.end(), [&](const Item& i) { return i.name == name; });
            if (it == in.end()) return ENOENT;
            if (end < path.size() && !it->folder) return ENOTDIR;
            at = *it;
            so_far = so_far.empty() ? name : so_far + "/" + name;
            from = end + 1;
        }
        out = at;
        return 0;
    }

    // What's in a folder; asked of the device again if `fresh`, else as it was last.
    int children(const std::string& path, const Item& at, std::vector<Item>& out, bool fresh) {
        if (!fresh) if (const auto it = known_.find(path); it != known_.end()) { out = it->second; return 0; }
        out.clear();
        if (at.handle == 0 && at.storage == 0) {                           // the top: the storages
            std::vector<uint32_t> ids;
            if (const int rc = s_.storages(ids)) return errnoOf(rc);
            for (uint32_t id : ids) {
                ptp::StorageInfo si;
                if (s_.storage(id, si) != 0) continue;                    // (one that isn't there now)
                std::string name = !si.description.empty() ? si.description : !si.label.empty() ? si.label : "Storage";
                out.push_back({fileName(name), true, 0, 0, id, 0});
            }
        } else {
            std::vector<uint32_t> hs;
            if (const int rc = s_.handles(at.storage, at.handle, hs)) return errnoOf(rc);
            for (uint32_t h : hs) {
                ptp::ObjectInfo o;
                if (s_.object(h, o) != 0) continue;                       // (gone while it was listed)
                out.push_back({fileName(o.name), o.folder(), o.size, ptp::timeOf(o.modified.empty() ? o.captured : o.modified), at.storage, h});
            }
        }
        // Two of one name: the second is "name (2)" (before its extension), and so on.
        std::set<std::string> taken;
        for (auto& i : out) {
            if (taken.insert(i.name).second) continue;
            const size_t dot = i.folder ? std::string::npos : i.name.rfind('.');
            const std::string stem = dot == std::string::npos || dot == 0 ? i.name : i.name.substr(0, dot);
            const std::string ext = stem.size() == i.name.size() ? "" : i.name.substr(dot);
            for (int n = 2;; ++n)
                if (const std::string again = stem + " (" + std::to_string(n) + ")" + ext; taken.insert(again).second) { i.name = again; break; }
        }
        known_[path] = out;
        return 0;
    }
    void forget(const std::string& path) {
        std::erase_if(known_, [&](const auto& k) { return k.first == path || k.first.starts_with(path.empty() ? "" : path + "/"); });
    }

    Session& s_;
    std::map<std::string, std::vector<Item>> known_;
};

}  // namespace fbx::xserver::mtp
