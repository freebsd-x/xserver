// A package is trusted by the keys imported for that, and no longer once they are removed.

#include "xserver/pkg_signing_service.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"
#include <gtest/gtest.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage&) {} }

using namespace fbx::xserver;
using namespace fbx::shared;
namespace fs = std::filesystem;

namespace {
int sh(const std::string& c) { return std::system((c + " >/dev/null 2>&1").c_str()); }

class PkgSigning : public ::testing::Test {
protected:
    std::string home_;
    void SetUp() override {
        if (sh("command -v gpg && command -v gpgv") != 0) GTEST_SKIP() << "no gpg here";
        char at[] = "/tmp/fbx-sign-XXXXXX";                 // (short: gpg's agent has a socket in it)
        home_ = ::mkdtemp(at);
        fs::create_directory(home_ + "/gnupg");
        fs::permissions(home_ + "/gnupg", fs::perms::owner_all);
        ::setenv("HOME", home_.c_str(), 1);
        ::setenv("GNUPGHOME", (home_ + "/gnupg").c_str(), 1);
        std::ofstream(home_ + "/app.xpkg") << "an app";
        for (const char* who : {"maker", "friend"}) {
            const std::string w = who;
            ASSERT_EQ(sh("gpg --batch --passphrase '' --quick-gen-key " + w + "@example.org ed25519 sign never"), 0);
            ASSERT_EQ(sh("gpg --batch --armor -o " + home_ + "/" + w + ".asc --export " + w + "@example.org"), 0);
        }
        ASSERT_EQ(sh("gpg --batch -o " + home_ + "/binary.gpg --export maker@example.org"), 0);
        sign("maker");
    }
    void TearDown() override {
        if (home_.empty()) return;
        sh("gpgconf --kill all");
        std::error_code ec;
        fs::remove_all(home_, ec);
    }
    void sign(const std::string& who) {
        fs::remove(home_ + "/app.xpkg.sig");
        ASSERT_EQ(sh("gpg --batch -u " + who + "@example.org -o " + home_ + "/app.xpkg.sig --detach-sign " + home_ + "/app.xpkg"), 0);
    }
    bool trusted() { return PkgSigningService::VerifyPackage(home_ + "/app.xpkg").ok; }
    template <class R>
    XBusMessage ask(PackageSigningOpcode op, const R& req) {
        int sv[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv), 0);
        auto server = std::make_shared<IpcSocket>(UniqueFd(sv[0]));
        IpcSocket peer{UniqueFd(sv[1])};
        XBusMessage m{};
        m.opcode_ = static_cast<uint32_t>(op);
        std::memcpy(m.payload_, &req, sizeof(req));
        PkgSigningService::ProcessMessage(server, m);
        XBusMessage out{};
        const auto r = peer.receiveMessage();
        EXPECT_TRUE(r.has_value());
        if (r) std::memcpy(&out, r->first.data(), std::min(r->first.size(), sizeof(out)));
        return out;
    }
    void import(const std::string& file) {
        PkgKeyImportRequest r{};
        std::strncpy(r.path_, (home_ + "/" + file).c_str(), sizeof(r.path_) - 1);
        (void)ask(PackageSigningOpcode::ImportKey, r);
    }
    PkgKeyListPage keys() {
        PkgKeyListPage p{};
        const auto m = ask(PackageSigningOpcode::ListKeys, PkgKeyPageRequest{});
        std::memcpy(&p, m.payload_, sizeof(p));
        return p;
    }
    void remove(const char* fingerprint) {
        PkgKeyIdRequest r{};
        std::strncpy(r.fingerprint_, fingerprint, sizeof(r.fingerprint_) - 1);
        (void)ask(PackageSigningOpcode::RemoveKey, r);
    }
};
}  // namespace

TEST_F(PkgSigning, OnlyByAKeyImportedAndNotRemoved) {
    EXPECT_FALSE(trusted()) << "by a key of the person's own keyring, never imported here";
    import("maker.asc");
    EXPECT_TRUE(trusted());
    sign("friend");
    EXPECT_FALSE(trusted());
    sign("maker");
    remove("");                                              // (no key: none goes)
    ASSERT_EQ(keys().total_, 1u);
    std::ofstream(home_ + "/app.xpkg", std::ios::app) << "!";
    EXPECT_FALSE(trusted()) << "the package was changed";
    sign("maker");
    EXPECT_TRUE(trusted());
    remove(keys().entries_[0].fingerprint_);
    EXPECT_EQ(keys().total_, 0u);
    EXPECT_FALSE(trusted()) << "its key was removed";
}

TEST_F(PkgSigning, KeysAreListedByTheirNames) {
    import("maker.asc");
    import("friend.asc");
    import("binary.gpg");                                    // (all within a second)
    auto p = keys();
    ASSERT_EQ(p.total_, 3u);
    const auto called = [&](const char* name) {
        for (const auto& e : p.entries_) if (std::string(e.name_) == name) return std::string(e.fingerprint_);
        return std::string();
    };
    EXPECT_NE(called("friend"), "");
    EXPECT_NE(called("binary"), "");
    ASSERT_NE(called("maker"), "");
    remove(called("maker").c_str());                         // it alone, though the others' numbers start as its does
    p = keys();
    EXPECT_EQ(p.total_, 2u);
    EXPECT_EQ(called("maker"), "");
}

TEST_F(PkgSigning, AKeyThatIsntText) {
    import("binary.gpg");
    EXPECT_TRUE(trusted());
}
