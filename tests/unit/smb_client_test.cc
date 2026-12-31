// Our SMB client against a made-up server in the same program, over a socket pair: the server
// checks the NTLMv2 proof as a real one does, makes the same keys, signs or seals its answers,
// and keeps its files in memory. What's checked is the whole conversation, both sides keeping
// to MS-SMB2, and that a wrong password, a changed answer and an unknown share are refused.
#include "xserver/smb/smb_client.h"
#include "xserver/smb/srvsvc.h"

#include <gtest/gtest.h>
#include <map>
#include <sys/socket.h>
#include <random>
#include <thread>

using namespace fbx::xserver::smb;
using namespace fbx::xserver::smb::wire;

namespace {

struct Config {
    uint16_t dialect = k311;
    Cipher cipher = kAes128Gcm;
    std::string password = "바다 2026";
    bool tamper = false;            // flip a byte of each signed answer after the sign-in
    bool must_seal = false;
    std::vector<std::pair<std::string, uint32_t>> shares = {{"사진", 0}, {"IPC$", 0x80000003}, {"C$", 0x80000000}, {"printer", 1}, {"backup$", 0}};
};

// NetShareEnumAll's answer at level 1, as MS-SRVS lays it out.
Bytes enumStub(const std::vector<std::pair<std::string, uint32_t>>& shares) {
    using namespace fbx::xserver::smb::rpc;
    Bytes b;
    put32(b, 1); put32(b, 1);
    put32(b, 0x20000);
    put32(b, static_cast<uint32_t>(shares.size()));
    put32(b, 0x20004);
    put32(b, static_cast<uint32_t>(shares.size()));
    uint32_t ref = 0x20008;
    for (const auto& [name, type] : shares) { put32(b, ref++); put32(b, type); put32(b, ref++); }
    for (const auto& [name, type] : shares) {
        Bytes tmp;
        string(tmp, name, 0);
        b.insert(b.end(), tmp.begin() + 4, tmp.end());   // (deferred: no pointer again)
        Bytes remark;
        string(remark, "", 0);
        b.insert(b.end(), remark.begin() + 4, remark.end());
    }
    put32(b, static_cast<uint32_t>(shares.size()));
    put32(b, 0x30000); put32(b, 0);
    put32(b, 0);
    return b;
}

class Server {
public:
    Server(int fd, Config c) : fd_(fd), c_(std::move(c)) {
        files_[""] = {true, {}};
        files_["old"] = {true, {}};
        files_["old/note.txt"] = {false, Bytes{'h', 'i'}};
    }
    void run() {
        Bytes m;
        while (receive(m)) {
            bool sealed = false;
            if (m[0] == 0xFD) {
                const auto d = decrypt(keys_.encrypt, session_, m.data(), m.size(), cipher());   // (the client's sending key)
                if (!d) return;
                m = *d;
                sealed = true;
            }
            const auto h = readHeader(m.data(), m.size());
            if (!h) return;
            // Message ids as credits say: each request's id after the last one's charge.
            if (h->message != next_id_) { std::fprintf(stderr, "id %llu, wanted %llu\n", (unsigned long long)h->message, (unsigned long long)next_id_); return; }
            next_id_ += std::max<uint16_t>(1, h->credit_charge);
            if (h->command == kRead) ++reads_;
            if (h->command == kWrite) ++writes_;
            if (signed_in_ && !sealed && !signedRight(signing_, keys_.signing, m)) { fail(*h, kStatusAccessDenied); continue; }
            handle(*h, m, sealed);
        }
    }
    std::map<std::string, std::pair<bool, Bytes>> files_;   // path → (folder, bytes)
    std::map<std::string, std::string> links_;
    int reads_ = 0, writes_ = 0;
    uint64_t next_id_ = 0;

private:
    void handle(const Header& h, const Bytes& m, bool sealed) {
        const uint8_t* r = m.data() + kHeader;
        switch (h.command) {
        case kNegotiate: {
            pre_.add(m);
            Bytes b;
            put16(b, 65); put16(b, kSigningEnabled | kSigningRequired); put16(b, c_.dialect);
            const size_t count_at = b.size();
            put16(b, 0);
            b.insert(b.end(), 16, 0x44);
            put32(b, kCapEncryption | kCapLargeMtu);
            put32(b, 1 << 20); put32(b, 1 << 20); put32(b, 1 << 20);
            put64(b, 0); put64(b, 0);
            put16(b, 0); put16(b, 0);
            const size_t ctx_at = b.size();
            put32(b, 0);
            if (c_.dialect == k311) {
                while ((kHeader + b.size()) % 8) b.push_back(0);
                set32(b, ctx_at, static_cast<uint32_t>(kHeader + b.size()));
                uint16_t n = 0;
                const auto ctx = [&](uint16_t type, const Bytes& d) {
                    while ((kHeader + b.size()) % 8) b.push_back(0);
                    put16(b, type); put16(b, static_cast<uint16_t>(d.size())); put32(b, 0);
                    b.insert(b.end(), d.begin(), d.end());
                    ++n;
                };
                Bytes pre; put16(pre, 1); put16(pre, 32); put16(pre, kSha512); pre.insert(pre.end(), 32, 1);
                ctx(kCtxPreauth, pre);
                Bytes enc; put16(enc, 1); put16(enc, c_.cipher);
                ctx(kCtxEncryption, enc);
                Bytes sig; put16(sig, 1); put16(sig, kAesCmac);
                ctx(kCtxSigning, sig);
                set16(b, count_at, n);
                signing_ = kAesCmac;
            } else {
                signing_ = c_.dialect == k210 ? kHmacSha256 : kAesCmac;
            }
            reply(h, b, kStatusOk, false, true);
            return;
        }
        case kSessionSetup: {
            const uint16_t at = get16(r + 12), len = get16(r + 14);
            const auto tok = spnegoRead(m.data() + at, len);
            const bool first = tok && tok->ntlm.empty();
            if (session_ == 0 || first) {
                pre_.add(m);
                session_ = 0x77;
                // NTLM's challenge, with the server's time.
                Bytes ti;
                const auto av = [&](uint16_t id, const Bytes& v) { put16(ti, id); put16(ti, static_cast<uint16_t>(v.size())); ti.insert(ti.end(), v.begin(), v.end()); };
                av(kAvNbDomain, utf16("WORKGROUP"));
                av(kAvNbComputer, utf16("NAS"));
                av(kAvTimestamp, {0, 0x80, 0x3e, 0xd5, 0xde, 0xb1, 0x9d, 0x01});
                put16(ti, 0); put16(ti, 0);
                Bytes ch = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0};
                put32(ch, 2); put16(ch, 0); put16(ch, 0); put32(ch, 56);
                put32(ch, kOurFlags);
                challenge_ = {9, 8, 7, 6, 5, 4, 3, 2};
                ch.insert(ch.end(), challenge_.begin(), challenge_.end());
                ch.resize(40, 0);
                put16(ch, static_cast<uint16_t>(ti.size())); put16(ch, static_cast<uint16_t>(ti.size())); put32(ch, 56);
                ch.resize(56, 0);
                ch.insert(ch.end(), ti.begin(), ti.end());
                using namespace fbx::xserver::smb::detail;
                Bytes body = der(0xa0, Bytes{0x0a, 0x01, 0x01});
                const Bytes tokb = der(0xa2, der(0x04, ch));
                body.insert(body.end(), tokb.begin(), tokb.end());
                const Bytes spnego = der(0xa1, der(0x30, body));
                Bytes b;
                put16(b, 9); put16(b, 0); put16(b, kHeader + 8); put16(b, static_cast<uint16_t>(spnego.size()));
                b.insert(b.end(), spnego.begin(), spnego.end());
                reply(h, b, kStatusMoreProcessing, false, true);
                return;
            }
            pre_.add(m);
            // The answer: the proof checked with the password the server knows.
            const Bytes& a = tok->ntlm;
            const auto field = [&](int i) {
                const uint16_t l = get16(&a[12 + 8 * i]);
                const uint32_t o = get32(&a[16 + 8 * i]);
                return Bytes(a.begin() + o, a.begin() + o + l);
            };
            const Bytes nt = field(1), domain = field(2), user = field(3), enc = field(5);
            const Key k = ntowfv2(c_.password, utf8(user.data(), user.size()), utf8(domain.data(), domain.size()));
            Bytes in(challenge_.begin(), challenge_.end());
            in.insert(in.end(), nt.begin() + 16, nt.end());
            const Key proof = hmacMd5(k.data(), 16, in);
            if (std::memcmp(proof.data(), nt.data(), 16) != 0) { fail(h, kStatusLogonFailure); return; }
            const Key base = hmacMd5(k.data(), 16, Bytes(proof.begin(), proof.end()));
            const Bytes exported = rc4(base.data(), 16, enc.data(), enc.size());
            Key sk;
            std::copy(exported.begin(), exported.end(), sk.begin());
            keys_ = sessionKeys(c_.dialect, sk, pre_);
            Bytes b;
            put16(b, 9); put16(b, c_.must_seal ? kSessionEncrypt : 0); put16(b, 0); put16(b, 0);
            signed_in_ = true;
            reply(h, b, kStatusOk, false, false);   // (signed, never sealed)
            return;
        }
        case kTreeConnect: {
            const std::string path = utf8(m.data() + get16(r + 4), get16(r + 6));
            const bool ipc = path == "\\\\nas\\IPC$";
            if (path != "\\\\nas\\사진" && !ipc) { fail(h, kStatusBadShare, sealed); return; }
            Bytes b;
            put16(b, 16); b.push_back(ipc ? kSharePipe : kShareDisk); b.push_back(0); put32(b, 0); put32(b, 0); put32(b, 0x1f01ff);
            Header t = h;
            t.tree = ipc ? 1 : 9;
            reply(t, b, kStatusOk, sealed);
            return;
        }
        case kCreate: {
            if (h.tree == 1) {   // IPC$: only the srvsvc pipe
                if (utf8(m.data() + get16(r + 44), get16(r + 46)) != "srvsvc") { fail(h, kStatusNotFound, sealed); return; }
                const uint64_t id = ++handle_;
                handles_[id] = {"\x01pipe", false};
                Bytes b;
                put16(b, 89); b.resize(64, 0); put64(b, id); put64(b, id); put32(b, 0); put32(b, 0);
                reply(h, b, kStatusOk, sealed);
                return;
            }
            std::string path = utf8(m.data() + get16(r + 44), get16(r + 46));
            for (char& ch : path) if (ch == '\\') ch = '/';
            const uint32_t disposition = get32(r + 36), options = get32(r + 40);
            if (const auto l = links_.find(path); l != links_.end() && !(options & kOpenLink)) path = l->second;   // (a junction)
            const bool exists = files_.count(path);
            const std::string parent = path.find('/') == std::string::npos ? "" : path.substr(0, path.rfind('/'));
            if (disposition == kCreateNew) {
                if (exists) { fail(h, kStatusCollision, sealed); return; }
                if (!files_.count(parent) || !files_[parent].first) { fail(h, kStatusPathNotFound, sealed); return; }
                files_[path] = {(options & kDirectoryFile) != 0, {}};
            } else if (!exists) { fail(h, kStatusNotFound, sealed); return; }
            const bool folder = files_[path].first;
            if ((options & kDirectoryFile) && !folder) { fail(h, kStatusNotDirectory, sealed); return; }
            if ((options & kNonDirectoryFile) && folder) { fail(h, kStatusIsDirectory, sealed); return; }
            const uint64_t id = ++handle_;
            handles_[id] = {path, false};
            const uint64_t ft = 1767052800ull * 10000000ull + 116444736000000000ull;
            Bytes b;
            put16(b, 89); b.push_back(0); b.push_back(0); put32(b, 1);
            put64(b, ft); put64(b, ft); put64(b, ft); put64(b, ft);
            put64(b, files_[path].second.size()); put64(b, files_[path].second.size());
            put32(b, folder ? kAttrDirectory : kAttrNormal); put32(b, 0);
            put64(b, id); put64(b, id); put32(b, 0); put32(b, 0);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kQueryDirectory: {
            auto& hd = handles_[get64(r + 16)];
            if (hd.listed) { fail(h, kStatusNoMoreFiles, sealed); return; }
            hd.listed = true;
            Bytes list;
            const std::string prefix = hd.path.empty() ? "" : hd.path + "/";
            std::vector<std::string> names = {".", ".."};
            for (const auto& [p, f] : files_)
                if (!p.empty() && p.rfind(prefix, 0) == 0 && p.find('/', prefix.size()) == std::string::npos) names.push_back(p);
            for (size_t i = 0; i < names.size(); ++i) {
                const std::string& p = names[i];
                const bool dot = p == "." || p == "..";
                const Bytes n = utf16le(dot ? p : p.substr(prefix.size()));
                const size_t start = list.size();
                put32(list, 0); put32(list, 0);
                for (int t = 0; t < 4; ++t) put64(list, 1767052800ull * 10000000ull + 116444736000000000ull);
                const auto& f = dot ? files_[""] : files_[p];
                put64(list, f.second.size()); put64(list, f.second.size());
                put32(list, f.first ? kAttrDirectory : kAttrNormal);
                put32(list, static_cast<uint32_t>(n.size()));
                list.insert(list.end(), n.begin(), n.end());
                if (i + 1 < names.size()) {
                    while (list.size() % 8) list.push_back(0);
                    set32(list, start, static_cast<uint32_t>(list.size() - start));
                }
            }
            Bytes b;
            put16(b, 9); put16(b, kHeader + 8); put32(b, static_cast<uint32_t>(list.size()));
            b.insert(b.end(), list.begin(), list.end());
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kRead: {
            if (handles_[get64(r + 16)].path == "\x01pipe") {   // the rest of an RPC answer
                if (pipe_.empty()) { fail(h, 0xC00000B0, sealed); return; }
                const Bytes piece = pipe_.front();
                pipe_.erase(pipe_.begin());
                Bytes b;
                put16(b, 17); b.push_back(kHeader + 16); b.push_back(0); put32(b, static_cast<uint32_t>(piece.size())); put32(b, 0); put32(b, 0);
                b.insert(b.end(), piece.begin(), piece.end());
                reply(h, b, pipe_.empty() ? uint32_t{kStatusOk} : uint32_t{kStatusBufferOverflow}, sealed);
                return;
            }
            const uint32_t len = get32(r + 4);
            const uint64_t off = get64(r + 8);
            const Bytes& data = files_[handles_[get64(r + 16)].path].second;
            if (off >= data.size()) { fail(h, kStatusEndOfFile, sealed); return; }
            const size_t n = std::min<size_t>(len, data.size() - off);
            Bytes b;
            put16(b, 17); b.push_back(kHeader + 16); b.push_back(0); put32(b, static_cast<uint32_t>(n)); put32(b, 0); put32(b, 0);
            b.insert(b.end(), data.begin() + off, data.begin() + off + n);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kWrite: {
            const uint16_t at = get16(r + 2);
            const uint32_t len = get32(r + 4);
            const uint64_t off = get64(r + 8);
            Bytes& data = files_[handles_[get64(r + 16)].path].second;
            if (data.size() < off + len) data.resize(off + len);
            std::copy(m.begin() + at, m.begin() + at + len, data.begin() + off);
            Bytes b;
            put16(b, 17); put16(b, 0); put32(b, len); put32(b, 0); put16(b, 0); put16(b, 0);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kSetInfo: {
            auto& hd = handles_[get64(r + 16)];
            const uint8_t klass = r[3];
            const uint8_t* buf = m.data() + get16(r + 8);
            if (klass == kFileDisposition) {
                const std::string prefix = hd.path + "/";
                for (const auto& [p, f] : files_) if (p.rfind(prefix, 0) == 0) { fail(h, kStatusNotEmpty, sealed); return; }
                hd.remove = buf[0] != 0;
            } else if (klass == kFileRename) {
                std::string to = utf8(buf + 20, get32(buf + 16));
                for (char& ch : to) if (ch == '\\') ch = '/';
                if (files_.count(to) && !buf[0]) { fail(h, kStatusCollision, sealed); return; }
                files_[to] = files_[hd.path];
                files_.erase(hd.path);
                hd.path = to;
            }
            Bytes b;
            put16(b, 2);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kIoctl: {
            if (get32(r + 4) != kPipeTransceive) { fail(h, 0xC0000010, sealed); return; }
            const Bytes pdu(m.begin() + get32(r + 24), m.begin() + get32(r + 24) + get32(r + 28));
            Bytes out;
            if (pdu[2] == fbx::xserver::smb::rpc::kBind) {
                out = {5, 0, fbx::xserver::smb::rpc::kBindAck, 3, 0x10, 0, 0, 0};
                put16(out, 0); put16(out, 0); put32(out, get32(&pdu[12]));
                put16(out, 4280); put16(out, 4280); put32(out, 0x1234);
                put16(out, 13); const char port[] = "\\PIPE\\srvsvc"; out.insert(out.end(), port, port + 13);
                while (out.size() % 4) out.push_back(0);
                out.push_back(1); out.push_back(0); put16(out, 0);
                put16(out, 0); put16(out, 0); out.insert(out.end(), fbx::xserver::smb::rpc::kNdr, fbx::xserver::smb::rpc::kNdr + 16); put32(out, 2);
                set16(out, 8, static_cast<uint16_t>(out.size()));
            } else {
                // The answer, in fragments of 4280 at most: the first now, the rest by READ.
                const Bytes stub = enumStub(c_.shares);
                const size_t room = 4280 - 24;
                for (size_t at = 0; at < stub.size(); at += room) {
                    const size_t n = std::min(room, stub.size() - at);
                    Bytes f = {5, 0, fbx::xserver::smb::rpc::kResponse, static_cast<uint8_t>((at == 0 ? 1 : 0) | (at + n == stub.size() ? 2 : 0)), 0x10, 0, 0, 0};
                    put16(f, static_cast<uint16_t>(24 + n)); put16(f, 0); put32(f, get32(&pdu[12]));
                    put32(f, static_cast<uint32_t>(stub.size() - at)); put16(f, 0); f.push_back(0); f.push_back(0);
                    f.insert(f.end(), stub.begin() + at, stub.begin() + at + n);
                    if (out.empty()) out = f; else pipe_.push_back(f);
                }
            }
            Bytes b;
            put16(b, 49); put16(b, 0); put32(b, kPipeTransceive); b.insert(b.end(), r + 8, r + 24);
            put32(b, 0); put32(b, 0); put32(b, kHeader + 48); put32(b, static_cast<uint32_t>(out.size())); put32(b, 0); put32(b, 0);
            b.insert(b.end(), out.begin(), out.end());
            reply(h, b, pipe_.empty() ? uint32_t{kStatusOk} : uint32_t{kStatusBufferOverflow}, sealed);
            return;
        }
        case kTreeDisconnect: {
            Bytes b;
            put16(b, 4); put16(b, 0);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kQueryInfo: {
            Bytes info;
            put64(info, 1000); put64(info, 300); put64(info, 300); put32(info, 8); put32(info, 512);
            Bytes b;
            put16(b, 9); put16(b, kHeader + 8); put32(b, static_cast<uint32_t>(info.size()));
            b.insert(b.end(), info.begin(), info.end());
            reply(h, b, kStatusOk, sealed);
            return;
        }
        case kClose: {
            const uint64_t id = get64(r + 8);
            if (handles_[id].remove) files_.erase(handles_[id].path);
            handles_.erase(id);
            Bytes b;
            put16(b, 60); b.resize(60, 0);
            reply(h, b, kStatusOk, sealed);
            return;
        }
        default:
            fail(h, 0xC0000002, sealed);
        }
    }

    void fail(const Header& h, uint32_t status, bool sealed = false) {
        Bytes b;
        put16(b, 9);
        b.resize(9, 0);
        reply(h, b, status, sealed);
    }

    void reply(Header h, const Bytes& body, uint32_t status, bool sealed, bool before_sign_in = false) {
        h.flags = kFlagResponse;
        h.status = status;
        h.session = session_;
        h.credits = 32;
        h.signature = {};
        Bytes msg = request(h, body);
        if (before_sign_in) { if (h.command == kNegotiate || status == kStatusMoreProcessing) pre_.add(msg); }
        else if (sealed) msg = encrypt(keys_.decrypt, session_, msg, nullptr, cipher());     // (the client's receiving key)
        else if (signed_in_) {
            sign(signing_, keys_.signing, msg);
            if (c_.tamper && h.command != kSessionSetup) msg.back() ^= 1;
        }
        const Bytes f = framed(msg);
        (void)!::write(fd_, f.data(), f.size());
    }

    bool receive(Bytes& out) {
        uint8_t head[4];
        if (::recv(fd_, head, 4, MSG_WAITALL) != 4) return false;
        const size_t len = static_cast<size_t>(head[1]) << 16 | head[2] << 8 | head[3];
        out.resize(len);
        return ::recv(fd_, out.data(), len, MSG_WAITALL) == static_cast<ssize_t>(len);
    }

    Cipher cipher() const { return c_.dialect == k311 ? c_.cipher : kAes128Ccm; }
    struct Handle { std::string path; bool remove = false; bool listed = false; };
    int fd_;
    Config c_;
    Preauth pre_;
    SessionKeys keys_{};
    Signing signing_ = kAesCmac;
    uint64_t session_ = 0, handle_ = 0;
    std::array<uint8_t, 8> challenge_{};
    bool signed_in_ = false;
    std::map<uint64_t, Handle> handles_;
    std::vector<Bytes> pipe_;
};

struct Pair {
    int fds[2];
    std::unique_ptr<Server> server;
    std::thread t;
    explicit Pair(Config c) {
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        server = std::make_unique<Server>(fds[1], std::move(c));
        t = std::thread([this] { server->run(); });
    }
    ~Pair() {
        ::shutdown(fds[0], SHUT_RDWR);
        t.join();
        ::close(fds[0]);
        ::close(fds[1]);
    }
};

}  // namespace

TEST(SmbClient, AFolderUsed) {
    Pair p({});
    Client c(p.fds[0], 3000);
    ASSERT_EQ(c.signIn("nas", "WORKGROUP\\anna", "바다 2026"), 0);
    EXPECT_EQ(c.dialect(), k311);
    EXPECT_TRUE(c.sealed());
    ASSERT_EQ(c.share("사진"), 0);
    std::vector<Entry> top;
    ASSERT_EQ(c.list("", top), 0);
    ASSERT_EQ(top.size(), 1u);
    EXPECT_EQ(top[0].name, "old");
    EXPECT_TRUE(top[0].info.folder());
    ASSERT_EQ(c.makeFolder("여름"), 0);
    EXPECT_EQ(c.makeFolder("여름"), EEXIST);
    // A file of 200 KB: four writes, then read back in four.
    Bytes data(200 * 1024);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 31);
    size_t given = 0;
    uint64_t written = 0;
    ASSERT_EQ(c.makeFile("여름/바다.jpg", [&](uint8_t* to, size_t room) {
        const size_t n = std::min(room, data.size() - given);
        std::memcpy(to, data.data() + given, n);
        given += n;
        return n;
    }, &written), 0);
    EXPECT_EQ(written, data.size());
    EXPECT_EQ(p.server->files_["여름/바다.jpg"].second, data);
    Info info;
    ASSERT_EQ(c.stat("여름/바다.jpg", info), 0);
    EXPECT_EQ(info.size, data.size());
    EXPECT_EQ(info.written, 1767052800);
    Bytes back;
    ASSERT_EQ(c.download("여름/바다.jpg", [&](const uint8_t* d, size_t n) { back.insert(back.end(), d, d + n); return true; }), 0);
    EXPECT_EQ(back, data);
    EXPECT_EQ(c.download("여름", [](const uint8_t*, size_t) { return true; }), EISDIR);
    EXPECT_EQ(c.stat("없음", info), ENOENT);
    ASSERT_EQ(c.rename("여름/바다.jpg", "여름/파도.jpg", false), 0);
    EXPECT_EQ(c.rename("여름/파도.jpg", "old", false), EEXIST);
    EXPECT_EQ(c.remove("여름"), ENOTEMPTY);
    ASSERT_EQ(c.remove("여름/파도.jpg"), 0);
    ASSERT_EQ(c.remove("여름"), 0);
    EXPECT_EQ(c.remove(""), EPERM);
    EXPECT_FALSE(p.server->files_.count("여름"));
    // A junction goes itself, not the folder it points at.
    p.server->files_["target"] = p.server->files_["link"] = {true, {}};
    p.server->links_["link"] = "target";
    ASSERT_EQ(c.remove("link"), 0);
    EXPECT_FALSE(p.server->files_.count("link"));
    EXPECT_TRUE(p.server->files_.count("target"));
    Room room;
    ASSERT_EQ(c.space("", room), 0);
    EXPECT_EQ(room.free, 300u * 4096);
}

TEST(SmbClient, AWrongPassword) {
    Pair p({});
    Client c(p.fds[0], 3000);
    EXPECT_EQ(c.signIn("nas", "anna", "wrong"), EPERM);
}

TEST(SmbClient, AnUnknownFolder) {
    Pair p({});
    Client c(p.fds[0], 3000);
    ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
    EXPECT_EQ(c.share("없는 폴더"), ENOENT);
}

// Signed only (no sealing: the server offers no cipher); an answer changed on the way is refused.
TEST(SmbClient, SignedAndChanged) {
    {
        Config cfg;
        cfg.cipher = kNoCipher;
        Pair p(cfg);
        Client c(p.fds[0], 3000);
        ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
        EXPECT_FALSE(c.sealed());
        ASSERT_EQ(c.share("사진"), 0);
        std::vector<Entry> top;
        EXPECT_EQ(c.list("old", top), 0);
        ASSERT_EQ(top.size(), 1u);
        EXPECT_EQ(top[0].name, "note.txt");
    }
    {
        Config cfg;
        cfg.cipher = kNoCipher;
        cfg.tamper = true;
        Pair p(cfg);
        Client c(p.fds[0], 3000);
        ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
        EXPECT_EQ(c.share("사진"), EACCES);
    }
}

// Older servers: 2.1 signs with HMAC-SHA256 and can't seal; 3.0.2 seals with AES-128-CCM.
TEST(SmbClient, OlderDialects) {
    for (const uint16_t d : {k210, k302}) {
        Config cfg;
        cfg.dialect = d;
        Pair p(cfg);
        Client c(p.fds[0], 3000);
        ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0) << std::hex << d;
        EXPECT_EQ(c.dialect(), d);
        EXPECT_EQ(c.sealed(), d == k302);
        ASSERT_EQ(c.share("사진"), 0);
        Bytes back;
        ASSERT_EQ(c.download("old/note.txt", [&](const uint8_t* x, size_t n) { back.insert(back.end(), x, x + n); return true; }), 0);
        EXPECT_EQ(back, Bytes({'h', 'i'}));
    }
}

// A server that insists on sealing: 3.0.2 with AES-128-CCM, and 3.1.1 choosing CCM over GCM.
TEST(SmbClient, SealedWithCcm) {
    for (const uint16_t d : {k302, k311}) {
        Config cfg;
        cfg.dialect = d;
        cfg.cipher = kAes128Ccm;
        cfg.must_seal = true;
        Pair p(cfg);
        Client c(p.fds[0], 3000);
        ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
        EXPECT_TRUE(c.sealed());
        ASSERT_EQ(c.share("사진"), 0);
        Bytes back;
        ASSERT_EQ(c.download("old/note.txt", [&](const uint8_t* x, size_t n) { back.insert(back.end(), x, x + n); return true; }), 0);
        EXPECT_EQ(back, Bytes({'h', 'i'}));
    }
}

// A server that insists on sealing that 2.1 can't do: said, not quietly sent in the open.
TEST(SmbClient, SealingWeCantDo) {
    Config cfg;
    cfg.dialect = k210;
    cfg.must_seal = true;
    Pair p(cfg);
    Client c(p.fds[0], 3000);
    EXPECT_EQ(c.signIn("nas", "anna", "바다 2026"), ENOTSUP);
}

TEST(SmbClient, NobodyAnswers) {
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    Client c(fds[0], 200);
    EXPECT_EQ(c.signIn("nas", "anna", "x"), ENOTCONN);
    ::close(fds[1]);
    Client d(fds[0], 200);
    EXPECT_EQ(d.signIn("nas", "anna", "x"), ENOTCONN);
    ::close(fds[0]);
}

// The computer's shares, through IPC$'s srvsvc: hidden and printer shares left out; a long list
// comes in several fragments, the first by IOCTL, the rest by READ; the folder used before stays.
TEST(SmbClient, TheComputersShares) {
    Pair p({});
    Client c(p.fds[0], 3000);
    ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
    std::vector<std::string> names;
    ASSERT_EQ(c.shares(names), 0);
    EXPECT_EQ(names, std::vector<std::string>({"사진"}));
    Config many;
    for (int i = 0; i < 300; ++i) many.shares.push_back({"폴더 " + std::to_string(i), 0});
    Pair q(many);
    Client d(q.fds[0], 3000);
    ASSERT_EQ(d.signIn("nas", "anna", "바다 2026"), 0);
    ASSERT_EQ(d.share("사진"), 0);
    ASSERT_EQ(d.shares(names), 0);
    EXPECT_EQ(names.size(), 301u);
    EXPECT_EQ(names.back(), "폴더 299");
    EXPECT_GE(enumStub(many.shares).size(), 3 * 4280u);   // (several fragments, really)
    std::vector<Entry> top;
    ASSERT_EQ(d.list("", top), 0);                          // (still 사진)
    EXPECT_EQ(top.size(), 1u);
}

TEST(SmbClient, SharesAnswerRead) {
    using namespace fbx::xserver::smb::rpc;
    EXPECT_TRUE(shareNames(enumStub({{"a", 0}})));
    Bytes bad = enumStub({{"a", 0}});
    bad.back() = 5;                                         // the call's result: access denied
    EXPECT_FALSE(shareNames(bad));
    std::mt19937 rng(4);
    for (int i = 0; i < 20000; ++i) {
        Bytes b = enumStub({{"사진", 0}, {"x$", 0}, {"y", 1}});
        for (int j = 0, k = 1 + rng() % 4; j < k; ++j) b[rng() % b.size()] = static_cast<uint8_t>(rng());
        if (rng() % 3 == 0) b.resize(rng() % b.size());
        (void)shareNames(b);
        Pdus pd;
        pd.add(b.data(), b.size());
    }
}

// Large MTU: a 3 MB file goes in pieces of 1 MB each way, ids following the credits charged.
TEST(SmbClient, BigPieces) {
    Pair p({});
    Client c(p.fds[0], 3000);
    ASSERT_EQ(c.signIn("nas", "anna", "바다 2026"), 0);
    ASSERT_EQ(c.share("사진"), 0);
    Bytes data(3 * 1024 * 1024 + 5);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7 + (i >> 16));
    size_t given = 0;
    ASSERT_EQ(c.makeFile("big.bin", [&](uint8_t* to, size_t room) {
        const size_t n = std::min(room, data.size() - given);
        std::memcpy(to, data.data() + given, n);
        given += n;
        return n;
    }), 0);
    EXPECT_EQ(p.server->writes_, 4);
    Bytes back;
    ASSERT_EQ(c.download("big.bin", [&](const uint8_t* d, size_t n) { back.insert(back.end(), d, d + n); return true; }), 0);
    EXPECT_EQ(back, data);
    EXPECT_EQ(p.server->reads_, 5);   // (four with bytes, one at the end)
}
