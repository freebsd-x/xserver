#pragma once

// xsmb's start, and its made-up one's: the first ask is SignIn; then what's asked of the
// folder. Makes the Tree (mtp_serve.h) by `connect(sign_in, tree)`: 0, or an errno. Asked of no
// folder, it says which there are, by `folders(sign_in, tree, names)`, and has done.

#include "xserver/mtp_serve.h"
#include "xserver/share_names.h"

#include <cstring>

namespace fbx::xserver::shares {

struct SignIn {
    std::string computer, folder, user, password;
    uint16_t    port = 445;
    ~SignIn() { ::explicit_bzero(password.data(), password.size()); }
};

template <class Tree, class Connect, class Folders>
int run(int sock, Tree& tree, Connect connect, Folders folders, uint64_t wire = mtpwire::kShareWire) {
    using namespace mtpwire;
    Ask a;
    if (!getAll(sock, &a, sizeof(a)) || a.magic != kMagic || a.op != Op::SignIn || a.len > 8192 || a.size == 0 || a.size > 65535) return 2;
    std::vector<uint8_t> body(a.len);
    if (a.len && !getAll(sock, body.data(), a.len)) return 2;
    auto words = split(body);
    ::explicit_bzero(body.data(), body.size());
    int e = EINVAL;
    std::string name;
    if (words.size() == 4 && goodComputer(words[0]) && (words[1].empty() || goodFolder(words[1])) && goodUser(words[2]) && goodPassword(words[3])) {
        SignIn in;
        in.computer = words[0];
        in.folder = name = words[1];
        in.user = words[2];
        in.password = words[3];
        in.port = static_cast<uint16_t>(a.size);
        ::explicit_bzero(words[3].data(), words[3].size());
        if (name.empty()) {
            std::vector<std::string> all;
            e = folders(in, tree, all);
            const std::string said = e ? "" : strings(all);
            (void)say(sock, What::Reply, e, wire, said.data(), said.size());
            return e ? 1 : 0;
        }
        e = connect(in, tree);
    }
    if (!say(sock, What::Reply, e, wire) || e) return 1;
    serve(sock, tree, name, 1);
    return 0;
}

}  // namespace fbx::xserver::shares
