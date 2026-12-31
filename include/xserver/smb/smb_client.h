#pragma once
// Our own SMB 2/3 client (MIT): one connection, one signed-in user, one shared folder. What xsmb
// does with a folder, done over a socket the caller connected (TCP 445), in place of Samba's
// libsmbclient. Written from MS-SMB2 and MS-NLMP, not from Samba.
//
//   Client c(fd);
//   c.signIn("nas", "WORKGROUP\\anna", "password")   // NEGOTIATE, then SESSION_SETUP twice
//   c.share("사진")                                  // TREE_CONNECT \\nas\사진
//   c.list("2026", entries) / c.stat / c.download / c.makeFile / c.makeFolder / c.rename /
//   c.remove / c.space
//
// Every call answers 0 or an errno. Once signed in (not as a guest), what's sent is signed, and
// sealed with AES-128-GCM or AES-128-CCM where the server can; what comes back must be the same, or
// it's refused (EACCES): nobody between can change it unseen.
//
// Reads and writes go in pieces of up to 1 MB where the server allows it (large MTU, paid for
// with the credits it grants). Not yet: several requests in flight, reconnecting.

#include "ntlm.h"
#include "smb2.h"
#include "smb2_ops.h"
#include "srvsvc.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <poll.h>
#include <sys/socket.h>
#include <string>
#include <unistd.h>

namespace fbx::xserver::smb {

class Client {
public:
    using Sink = std::function<bool(const uint8_t*, size_t)>;
    using Source = std::function<size_t(uint8_t*, size_t)>;
    static constexpr uint32_t kPiece = 64 * 1024;          // (one credit's worth)
    static constexpr uint32_t kBigPiece = 1024 * 1024;

    explicit Client(int fd, int timeout_ms = 15000) : fd_(fd), timeout_(timeout_ms) {}
    ~Client() { ::explicit_bzero(session_key_.data(), 16); ::explicit_bzero(&keys_, sizeof(keys_)); }

    uint16_t dialect() const { return agreed_.dialect; }
    bool sealed() const { return seal_; }
    bool guest() const { return guest_; }

    // user: "name" or "DOMAIN\name"; empty is a guest.
    int signIn(const std::string& computer, const std::string& user, const std::string& password) {
        computer_ = computer;
        Offer o;
        RAND_bytes(o.client_guid.data(), 16);
        RAND_bytes(o.salt.data(), 32);
        Bytes in;
        Header h;
        h.command = kNegotiate;
        h.credits = 1;
        if (int e = exchange(request(h, negotiateRequest(o)), in, false)) return e;
        const auto a = negotiateResponse(in.data(), in.size());
        if (!a) return EPROTO;
        agreed_ = *a;
        if (agreed_.dialect == k311) { pre_.add(sent_); pre_.add(in); }
        // SESSION_SETUP, first: NTLM's negotiate in SPNEGO.
        Who who;
        const size_t cut = user.find('\\');
        who.user = user.empty() ? "guest" : user.substr(cut == std::string::npos ? 0 : cut + 1);
        who.domain = cut == std::string::npos ? "" : user.substr(0, cut);
        who.password = password;
        who.workstation = "FREEBSDX";
        who.target = "cifs/" + computer;
        const Bytes ntlm1 = ntlmNegotiate();
        h = Header{};
        h.command = kSessionSetup;
        if (int e = exchange(request(h, sessionSetup(spnegoInit(ntlm1))), in, false, {kStatusMoreProcessing})) return e;
        if (agreed_.dialect == k311) { pre_.add(sent_); pre_.add(in); }
        const auto first = sessionSetupAnswer(in.data(), in.size());
        if (!first || first->status != kStatusMoreProcessing) return EPROTO;
        session_ = first->session;
        const auto token = spnegoRead(first->token.data(), first->token.size());
        if (!token) return EPROTO;
        const auto challenge = ntlmChallenge(token->ntlm.data(), token->ntlm.size());
        if (!challenge) return EPROTO;
        // Second: the answer, which proves the password without sending it.
        Signin s = ntlmAuthenticate(*challenge, who, ntlm1);
        ::explicit_bzero(who.password.data(), who.password.size());
        session_key_ = s.session_key;
        h = Header{};
        h.command = kSessionSetup;
        // With it, SPNEGO's check that nobody between changed the list of ways offered (MS-SPNG
        // 3.2.5.1: required when NTLM sends its MIC, as ours does).
        const Bytes mic = challenge->timestamp ? ntlmSign(s.session_key, spnegoMechList()) : Bytes{};
        if (int e = exchange(request(h, sessionSetup(spnegoResponse(s.message, mic))), in, false)) return e;
        if (agreed_.dialect == k311) pre_.add(sent_);   // (its answer, the last, isn't added)
        const auto done = sessionSetupAnswer(in.data(), in.size());
        if (!done || done->status != kStatusOk) return EPROTO;
        guest_ = done->flags & (kSessionGuest | kSessionNull);
        if (!user.empty() && guest_) return EPERM;   // (a wrong password isn't quietly a guest)
        keys_ = sessionKeys(agreed_.dialect, session_key_, pre_, agreed_.cipher);
        if (!guest_) {
            // The server signs its last answer with the keys only the right password gives.
            // (3.1.1 always signs it; older ones may not, and are checked from the next answer on.)
            const bool said = readHeader(in.data(), in.size())->flags & kFlagSigned;
            if ((said || agreed_.dialect == k311) && !signedRight(agreed_.signing, keys_.signing, in)) return EACCES;
            signing_ = true;
            const bool must_seal = done->flags & kSessionEncrypt;
            if (must_seal && !agreed_.encrypt_possible()) return ENOTSUP;
            seal_ = agreed_.encrypt_possible();
        } else if (agreed_.signing_required()) {
            return EACCES;   // (a guest can't sign; the server wants it)
        }
        return 0;
    }

    // The shared folder, by name.
    int share(const std::string& name) { return connectTree(name, kShareDisk); }

    // The computer's shared folders (the disk ones a person would open), asked of its srvsvc
    // through the IPC$ share. The folder connected to before, if any, stays the one used.
    int shares(std::vector<std::string>& out) {
        out.clear();
        const uint32_t folder = tree_;
        int e = connectTree("IPC$", kSharePipe);
        if (e) { tree_ = folder; return e; }
        Opened pipe;
        if ((e = open("srvsvc", kReadData | kWriteData | kReadAttributes | kSynchronize, kOpen, 0, pipe)) == 0) {
            Bytes got;
            if ((e = transceive(pipe.id, rpc::bind(), got)) == 0 && !rpc::bound(got.data(), got.size())) e = EPROTO;
            if (e == 0 && (e = transceive(pipe.id, rpc::enumRequest(computer_), got)) == 0) {
                rpc::Pdus pdus;
                pdus.add(got.data(), got.size());
                for (int pieces = 0; !pdus.done() && e == 0 && pieces < 1000; ++pieces) {   // (the rest, read from the pipe)
                    Bytes in;
                    if ((e = exchange(request(at(kRead), readRequest(pipe.id, 0, rpc::kMaxFrag)), in, true, {kStatusBufferOverflow}))) break;
                    const auto more = readAnswer(in.data(), in.size());
                    if (!more || more->empty()) { e = EPROTO; break; }
                    pdus.add(more->data(), more->size());
                }
                if (e == 0) {
                    const auto names = pdus.broken ? std::nullopt : rpc::shareNames(pdus.stub);
                    if (names) out = *names; else e = pdus.fault == 5 ? EACCES : EPROTO;   // (5: access denied)
                }
            }
            closeOne(pipe.id);
        }
        Bytes in;
        Bytes body;
        wire::put16(body, 4);
        wire::put16(body, 0);
        (void)exchange(request(at(kTreeDisconnect), body), in, true);
        tree_ = folder;
        return e;
    }

    int list(const std::string& path, std::vector<Entry>& out) {
        out.clear();
        Opened d;
        if (int e = open(path, kReadData | kReadAttributes | kSynchronize, kOpen, kDirectoryFile, d)) return e;
        int e = 0;
        for (bool first = true;; first = false) {
            Bytes in;
            if ((e = exchange(request(at(kQueryDirectory), queryDirectory(d.id, first)), in, true, {kStatusNoMoreFiles}))) break;
            const auto l = queryDirectoryAnswer(in.data(), in.size());
            if (!l) { e = EPROTO; break; }
            if (l->done) break;
            for (auto& x : l->entries) out.push_back(std::move(x));
            if (out.size() > 1000000) { e = EFBIG; break; }
        }
        closeOne(d.id);
        return e;
    }

    int stat(const std::string& path, Info& info) {
        Opened o;
        if (int e = open(path, kReadAttributes | kSynchronize, kOpen, 0, o)) return e;
        info = o.info;
        closeOne(o.id);
        return 0;
    }

    int download(const std::string& path, const Sink& sink) {
        Opened o;
        if (int e = open(path, kReadData | kReadAttributes | kSynchronize, kOpen, kNonDirectoryFile, o)) return e;
        int e = 0;
        for (uint64_t off = 0;;) {
            Bytes in;
            if ((e = exchange(request(at(kRead), readRequest(o.id, off, piece(agreed_.max_read))), in, true, {kStatusEndOfFile}))) break;
            const auto got = readAnswer(in.data(), in.size());
            if (!got) { e = EPROTO; break; }
            if (got->empty()) break;
            if (!sink(got->data(), got->size())) { e = ECANCELED; break; }
            off += got->size();
        }
        closeOne(o.id);
        return e;
    }

    // A new file (EEXIST if the name's taken), filled from `source` until it gives 0.
    int makeFile(const std::string& path, const Source& source, uint64_t* written = nullptr) {
        Opened o;
        if (int e = open(path, kWriteData | kReadAttributes | kSynchronize, kCreateNew, kNonDirectoryFile, o)) return e;
        std::vector<uint8_t> buf(piece(agreed_.max_write));
        uint64_t off = 0;
        int e = 0;
        while (e == 0) {
            const size_t n = source(buf.data(), buf.size());
            if (n == 0) break;
            for (size_t done = 0; done < n && e == 0;) {
                Bytes in;
                if ((e = exchange(request(at(kWrite), writeRequest(o.id, off, buf.data() + done, n - done)), in, true))) break;
                const auto w = writeAnswer(in.data(), in.size());
                if (!w || *w == 0 || *w > n - done) { e = EPROTO; break; }
                done += *w;
                off += *w;
            }
        }
        if (const int c = closeOne(o.id); e == 0) e = c;   // (a full disk may say so only now)
        if (written) *written = off;
        return e;
    }

    int makeFolder(const std::string& path) {
        Opened o;
        if (int e = open(path, kReadAttributes | kSynchronize, kCreateNew, kDirectoryFile, o)) return e;
        return closeOne(o.id);
    }

    int rename(const std::string& from, const std::string& to, bool replace) {
        Opened o;
        if (int e = open(from, kDelete | kSynchronize, kOpen, 0, o)) return e;
        Bytes in;
        int e = exchange(request(at(kSetInfo), setInfo(o.id, kFileRename, renameTo(to, replace))), in, true);
        if (const int c = closeOne(o.id); e == 0) e = c;
        return e;
    }

    // A file, or an empty folder (ENOTEMPTY if it isn't). A link (a junction) goes itself: opened
    // as any other, it was the folder it points at that went.
    int remove(const std::string& path) {
        if (path.empty()) return EPERM;   // (never the shared folder itself)
        Opened o;
        if (int e = open(path, kDelete | kReadAttributes | kSynchronize, kOpen, kOpenLink, o)) return e;
        Bytes in;
        int e = exchange(request(at(kSetInfo), setInfo(o.id, kFileDisposition, deleteOnClose())), in, true);
        if (const int c = closeOne(o.id); e == 0) e = c;
        return e;
    }

    int space(const std::string& path, Room& room) {
        Opened o;
        if (int e = open(path, kReadAttributes | kSynchronize, kOpen, 0, o)) return e;
        Bytes in;
        int e = exchange(request(at(kQueryInfo), queryInfo(o.id, kInfoFilesystem, kFsFullSize)), in, true);
        if (e == 0) {
            const auto b = queryInfoAnswer(in.data(), in.size());
            const auto r = b ? fullSize(*b) : std::nullopt;
            if (r) room = *r; else e = EPROTO;
        }
        closeOne(o.id);
        return e;
    }

private:
    int connectTree(const std::string& name, uint8_t kind) {
        Header h;
        h.command = kTreeConnect;
        Bytes in;
        if (int e = exchange(request(h, treeConnect("\\\\" + computer_ + "\\" + name)), in, true)) return e;
        const auto t = treeConnectAnswer(in.data(), in.size());
        if (!t) return EPROTO;
        if (t->type != kind) return ENOTDIR;
        if ((t->flags & kShareEncrypt) && !seal_) return ENOTSUP;
        tree_ = t->id;
        return 0;
    }

    // A write to the pipe and its answer in one: FSCTL_PIPE_TRANSCEIVE.
    int transceive(const FileId& pipe, const Bytes& out, Bytes& got) {
        Bytes in;
        if (int e = exchange(request(at(kIoctl), ioctl(pipe, kPipeTransceive, out)), in, true, {kStatusBufferOverflow})) return e;
        const auto o = ioctlAnswer(in.data(), in.size());
        if (!o) return EPROTO;
        got = *o;
        return 0;
    }

    // How much one read or write may carry: 64 KB, or up to 1 MB with large MTU, as the server's
    // most and the credits held allow.
    uint32_t piece(uint32_t servers_most) const {
        if (!(agreed_.capabilities & kCapLargeMtu)) return kPiece;
        const uint32_t by_credits = std::max<uint32_t>(1, credits_) * kPiece;
        return std::max<uint32_t>(4096, std::min({kBigPiece, servers_most ? servers_most : kPiece, by_credits}));
    }

    Header at(uint16_t command) const {
        Header h;
        h.command = command;
        return h;
    }

    int open(const std::string& path, uint32_t access, uint32_t disposition, uint32_t options, Opened& out) {
        Open o;
        o.path = path;
        o.access = access;
        o.disposition = disposition;
        o.options = options;
        Bytes in;
        if (int e = exchange(request(at(kCreate), create(o)), in, true)) return e;
        const auto c = createAnswer(in.data(), in.size());
        if (!c) return EPROTO;
        out = *c;
        return 0;
    }

    int closeOne(const FileId& f) {
        Bytes in;
        return exchange(request(at(kClose), closeRequest(f)), in, true);
    }

    // One request, its answer. `msg` is header + body as built; ids, session, tree, signing and
    // sealing are put in here. Statuses other than OK and `also` come back as their errno.
    int exchange(Bytes msg, Bytes& in, bool in_session, std::initializer_list<uint32_t> also = {}) {
        using namespace wire;
        // Each 64 KB of a read or write costs a credit (2.1 on, large MTU); the server grants more
        // with each answer.
        uint16_t charge = 1;
        const uint16_t command = get16(&msg[12]);
        if ((command == kRead || command == kWrite) && msg.size() >= kHeader + 8)
            charge = static_cast<uint16_t>(std::max<uint32_t>(1, (get32(&msg[kHeader + 4]) + kPiece - 1) / kPiece));
        set16(msg, 6, charge);
        const uint64_t id = next_;
        next_ += charge;
        credits_ -= std::min<uint32_t>(charge, credits_);
        for (int i = 0; i < 8; ++i) msg[24 + i] = static_cast<uint8_t>(id >> (8 * i));
        set16(msg, 14, 128);                                   // credits asked for
        for (int i = 0; i < 8; ++i) msg[40 + i] = static_cast<uint8_t>(session_ >> (8 * i));
        if (in_session) set32(msg, 36, tree_);
        Bytes out = msg;
        if (in_session && seal_) out = encrypt(keys_.encrypt, session_, msg, nullptr, agreed_.cipher);
        else if (in_session && signing_) sign(agreed_.signing, keys_.signing, out);
        if (out.empty()) return EIO;
        sent_ = msg;
        if (!sendAll(framed(out))) return ENOTCONN;
        for (;;) {
            Bytes raw;
            if (int e = receive(raw)) return e;
            bool was_sealed = false;
            if (raw.size() >= 4 && raw[0] == 0xFD) {
                if (!seal_) return EPROTO;
                const auto d = decrypt(keys_.decrypt, session_, raw.data(), raw.size(), agreed_.cipher);
                if (!d) return EACCES;
                raw = std::move(*d);
                was_sealed = true;
            }
            const auto h = readHeader(raw.data(), raw.size());
            if (!h || !(h->flags & kFlagResponse)) return EPROTO;
            if (h->message != id) return EPROTO;                // (one request at a time: nothing else is due)
            credits_ += h->credits;
            if (h->status == kStatusPending && (h->flags & kFlagAsync)) continue;   // (still working: the answer follows)
            if (in_session && !was_sealed) {
                if (seal_) return EACCES;                       // (sealed both ways, or nothing)
                if (signing_ && !((h->flags & kFlagSigned) && signedRight(agreed_.signing, keys_.signing, raw))) return EACCES;
            }
            bool ok = h->status == kStatusOk;
            for (const uint32_t s : also) ok = ok || h->status == s;
#ifdef SMB_DEBUG
            if (!ok) std::fprintf(stderr, "[smb] command %u status %08x\n", h->command, h->status);
#endif
            if (!ok) return errnoOf(h->status);
            in = std::move(raw);
            return 0;
        }
    }

    bool sendAll(const Bytes& b) {
        for (size_t done = 0; done < b.size();) {
            const ssize_t n = ::send(fd_, b.data() + done, b.size() - done, MSG_NOSIGNAL);   // (a server gone: an error, not SIGPIPE)
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
    }

    bool readAll(uint8_t* p, size_t n) {
        for (size_t done = 0; done < n;) {
            pollfd pf{fd_, POLLIN, 0};
            const int r = ::poll(&pf, 1, timeout_);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            const ssize_t got = ::read(fd_, p + done, n - done);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            done += static_cast<size_t>(got);
        }
        return true;
    }

    int receive(Bytes& out) {
        uint8_t head[4];
        if (!readAll(head, 4)) return ENOTCONN;
        const auto len = frameLength(head);
        if (!len || *len < kHeader || *len > (16u << 20)) return EPROTO;
        out.resize(*len);
        return readAll(out.data(), out.size()) ? 0 : ENOTCONN;
    }

    int fd_;
    int timeout_;
    std::string computer_;
    Agreed agreed_;
    Preauth pre_;
    Bytes sent_;                                               // (the last request as sent, unsealed)
    Key session_key_{};
    SessionKeys keys_{};
    uint64_t next_ = 0, session_ = 0;
    uint32_t credits_ = 1;
    uint32_t tree_ = 0;
    bool signing_ = false, seal_ = false, guest_ = false;
};

}  // namespace fbx::xserver::smb
