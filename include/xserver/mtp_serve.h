#pragma once

// The answering side of mtp_wire.h, for whatever has a tree of files: a phone (xmtp) or
// another computer's shared folder (xsmb). One ask at a time, until the desktop goes.
//
// A Tree has an Item (name, folder, size, mtime) and
//   int  list(path, std::vector<Item>&)
//   int  get(path, Item&)
//   int  download(item, sink)                      sink(bytes, n): false to stop
//   int  make(folder, name, is_folder, size, source)   source(room, n): how many came, 0 at the end.
//                                                  EEXIST if the name is taken: nothing's replaced
//   int  remove(path)                              a folder with all that's in it
//   uint64_t space(path)

#include "xserver/mtp_wire.h"

#include <algorithm>
#include <cstring>

namespace fbx::xserver::mtpwire {

template <class Tree>
void serve(int sock, Tree& tree, const std::string& name, uint64_t tops) {
    for (;;) {
        Ask a;
        if (!getAll(sock, &a, sizeof(a)) || a.magic != kMagic || a.len > 64 * 1024) return;
        std::vector<uint8_t> body(a.len);
        if (a.len && !getAll(sock, body.data(), a.len)) return;
        const auto words = split(body);
        const auto word = [&](size_t i) { return i < words.size() ? words[i] : std::string{}; };
        bool fine = true;
        switch (a.op) {
        case Op::Hello:
            fine = say(sock, What::Reply, 0, tops, name.data(), name.size());
            break;
        case Op::List: {
            std::vector<typename Tree::Item> in;
            const int e = tree.list(word(0), in);
            std::string out;
            for (const auto& i : in) {
                Entry r;
                r.folder = i.folder ? 1 : 0;
                r.size = i.size;
                r.mtime = i.mtime;
                out.append(reinterpret_cast<const char*>(&r), sizeof(r));
                out.append(i.name.c_str(), i.name.size() + 1);
            }
            fine = e ? say(sock, What::Reply, e) : say(sock, What::Reply, 0, in.size(), out.data(), out.size());
            break;
        }
        case Op::Get: {
            typename Tree::Item file;
            int e = tree.get(word(0), file);
            if (e == 0 && file.folder) e = EISDIR;
            if (!say(sock, What::Reply, e, file.size)) return;
            if (e) break;
            // (A file over 4 GB says 0xFFFFFFFF: the desktop counts what comes.)
            e = tree.download(file, [&](const uint8_t* p, size_t n) {
                for (size_t at = 0; at < n; at += kChunk)
                    if (!say(sock, What::Data, 0, 0, p + at, std::min<size_t>(kChunk, n - at))) { fine = false; return false; }
                return true;
            });
            if (!fine) return;
            fine = say(sock, What::End, e);
            break;
        }
        case Op::Put: {
            uint64_t left = a.size;
            std::vector<uint8_t> chunk;
            size_t at = 0;
            bool ended = false;
            const auto source = [&](uint8_t* p, size_t n) -> size_t {
                while (at == chunk.size()) {
                    if (ended || left == 0) return 0;
                    Said s;
                    if (!hear(sock, s, chunk, kChunk)) { fine = false; ended = true; return 0; }
                    at = 0;
                    if (s.what != What::Data || chunk.size() > left) { ended = true; chunk.clear(); return 0; }
                    left -= chunk.size();
                }
                const size_t k = std::min(n, chunk.size() - at);
                std::memcpy(p, chunk.data() + at, k);
                at += k;
                return k;
            };
            int e = tree.make(word(0), word(1), false, a.size, source);
            if (!fine) return;
            // What wasn't read (it was refused before), read and let go: the next ask follows it.
            while (!ended && left > 0) {
                Said s;
                if (!hear(sock, s, chunk, kChunk)) return;
                if (s.what != What::Data || chunk.size() > left) break;
                left -= chunk.size();
            }
            if (e == 0 && (ended && left > 0)) e = EIO;
            fine = say(sock, What::Reply, e);
            break;
        }
        case Op::Folder:
            fine = say(sock, What::Reply, tree.make(word(0), word(1), true, 0, {}));
            break;
        case Op::Remove:
            fine = say(sock, What::Reply, tree.remove(word(0)));
            break;
        case Op::Space:
            fine = say(sock, What::Reply, 0, tree.space(word(0)));
            break;
        default:
            fine = say(sock, What::Reply, ENOTSUP);
        }
        if (!fine) return;
    }
}

}  // namespace fbx::xserver::mtpwire
