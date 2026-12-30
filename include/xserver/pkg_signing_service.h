#pragma once

#include "shared/protocol.h"
#include <memory>
#include <string>

namespace fbx::xserver {

class IpcSocket;

// PkgSigningService — trust store management and .xpkg signature verification.
//
// Trust store  : the desktop folder's package-trust/keys/  (one .pub/.asc per key)
// Policy file  : the desktop folder's package-trust/policy
// Sidecar files: <pkg>.xpkg.minisig  (minisign) or  <pkg>.xpkg.sig  (GPG detached)
//
// AppManagerService calls VerifyPackage() before installing any .xpkg archive.
// When policy.require_signed_ == 1 the install is aborted on verification failure.
class PkgSigningService {
public:
    struct VerifyResult {
        bool        ok = false;
        std::string message = {};
        bool        has_signature = false;   // somebody signed it, whoever that was
        std::string signer = {};             // ok: the key's name, or the key ("": it isn't known which)
    };

    // Verify a .xpkg file against the trust store.
    static VerifyResult VerifyPackage(const std::string& xpkg_path) noexcept;

    // Read current signing policy from disk.
    static shared::PkgSigningPolicy GetPolicy() noexcept;

    // Handle com.freebsdx.PackageSigning XBus messages.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

private:
    static std::string trustDir() noexcept;   // the desktop folder's package-trust
    static std::string keysDir()  noexcept;   // the desktop folder's package-trust/keys
    static void broadcastChanged() noexcept;
};

} // namespace fbx::xserver
