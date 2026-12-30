#include "xserver/fs_noexcept.h"
#include "shared/app_data.h"
#include "shared/personal_data.h"
#include "xserver/pkg_signing_service.h"
#include "xserver/async_shell.h"
#include "xserver/ipc_socket.h"
#include "xserver/xbus_dispatcher.h"
#include "xserver/shell_util.h"
#include "xserver/spawn_util.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace fbx::xserver {

using namespace shared;

// ── Internal helpers ──────────────────────────────────────────────────────────

std::string PkgSigningService::trustDir() noexcept {
    const char* home = std::getenv("HOME");
    (void)home;
    return fbx::shared::appdata::desktop("package-trust");
}

std::string PkgSigningService::keysDir() noexcept {
    return trustDir() + "/keys";
}

void PkgSigningService::broadcastChanged() noexcept {
    XBusMessage msg{};
    msg.magic_ = XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.PackageSigning",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(PackageSigningOpcode::SigningChanged);
    BroadcastXBusMessage(msg);
}

// Parse the first two lines of a minisign .pub file.
// Returns {fingerprint, label}.
// For GPG .asc files returns {its number, the name}.
static std::pair<std::string,std::string> parsePubKey(const fs::path& p) noexcept {
    if (p.extension() == ".asc") {                   // "<its number>_<the name of the file imported>.asc"
        const std::string stem = p.stem().string();
        const size_t bar = stem.find('_');
        return {stem.substr(0, bar), bar == std::string::npos ? stem : stem.substr(bar + 1)};
    }
    std::ifstream f(p);
    if (!f) return {p.stem().string(), p.stem().string()};

    std::string line1, line2;
    std::getline(f, line1);
    std::getline(f, line2);

    // minisign: "untrusted comment: <label>\n<base64-key>"
    std::string label;
    const char* prefix = "untrusted comment: ";
    if (line1.size() > std::strlen(prefix) &&
        line1.compare(0, std::strlen(prefix), prefix) == 0) {
        label = line1.substr(std::strlen(prefix));
    } else {
        label = p.stem().string();
    }

    // Use first 16 alphanumeric chars of the base64 key as fingerprint
    std::string fp;
    for (char c : line2) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            fp += c;
            if (fp.size() == 16) break;
        }
    }
    if (fp.empty()) fp = p.stem().string();
    return {fp, label};
}

// A package's GPG signature is by one of the keys imported here, and not by just any in the
// person's own keyring: a key removed here was trusted still, as it was in that one too, and so
// was anyone they had ever written to.
static bool gpgTrusted(const fs::path& keys, const std::string& sig, const std::string& pkg) noexcept try {
    std::error_code ec;
    std::string at = (fs::temp_directory_path(ec) / "fbx-keys-XXXXXX").string();
    if (ec || !::mkdtemp(at.data())) return false;
    const std::string ring = at + "/key.gpg";
    bool good = false;
    for (fs::directory_iterator it(keys, ec), end; !ec && !good && it != end; it.increment(ec)) {
        std::error_code no;
        if (!it->is_regular_file(no) || it->path().extension() != ".asc") continue;
        // (As text, or as it is already: gpgv takes only the latter.)
        std::string first;
        { std::ifstream f(it->path()); std::getline(f, first); }
        const bool text = first.rfind("-----BEGIN", 0) == 0;
        fs::remove(ring, no);
        if (text ? spawnArgvRun({"gpg", "--quiet", "--batch", "--yes", "--dearmor", "-o", ring, "--", it->path().string()}, 30) != 0
                 : !fs::copy_file(it->path(), ring, no)) continue;
        good = spawnArgvRun({"gpgv", "--quiet", "--keyring", ring, "--", sig, pkg}, 30) == 0;
    }
    fs::remove_all(at, ec);
    return good;
} catch (...) { return false; }

// ── VerifyPackage ─────────────────────────────────────────────────────────────

PkgSigningService::VerifyResult
PkgSigningService::VerifyPackage(const std::string& xpkg_path) noexcept {
    std::string minisig = xpkg_path + ".minisig";
    std::string gpgsig  = xpkg_path + ".sig";

    bool has_minisig = fsn::exists(minisig);
    bool has_gpgsig  = !has_minisig && fsn::exists(gpgsig);

    if (!has_minisig && !has_gpgsig) {
        return {false, "no signature sidecar (.minisig or .sig) found"};
    }

    std::string kdir = keysDir();

    if (has_minisig) {
        if (spawn::firstExecutable({"/usr/local/bin/minisign", "/usr/bin/minisign"}).empty()) return {false, "it can't be checked: minisign isn't installed", true};
        // Try each trusted .pub key
        try {
            if (fs::exists(kdir)) {
                for (const auto& e : fs::directory_iterator(kdir)) {
                    if (!e.is_regular_file()) continue;
                    if (e.path().extension() != ".pub") continue;

                    // argv, no shell: a crafted package path can't inject a
                    // command that makes the check "succeed" (a verification
                    // bypass) — it is only ever an argument.
                    if (fbx::xserver::spawnArgvRun({"minisign", "-V", "-q", "-p", e.path().string(),
                                                    "-m", xpkg_path, "-x", minisig}, 30) == 0) {
                        auto [fp, lbl] = parsePubKey(e.path());
                        const std::string who = lbl.empty() ? fp : lbl;
                        return {true, "verified by key: " + who, true, who};
                    }
                }
            }
        } catch (...) {}
        return {false, "minisign signature present but not trusted by any imported key", true};
    }

    // GPG detached signature fallback
    if (gpgTrusted(kdir, gpgsig, xpkg_path)) return {true, "verified via GPG", true};
    return {false, "GPG signature not trusted by any imported key", true};
}

// ── GetPolicy ─────────────────────────────────────────────────────────────────

PkgSigningPolicy PkgSigningService::GetPolicy() noexcept {
    PkgSigningPolicy policy{};
    policy.require_signed_ = 0;
    policy.allow_unknown_  = 1;  // default: warn but allow unsigned

    fs::path pfile = fs::path(trustDir()) / "policy";
    std::ifstream f(pfile);
    if (!f) return policy;

    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("require_signed=", 0) == 0)
            policy.require_signed_ = (line[15] == '1') ? 1u : 0u;
        else if (line.rfind("allow_unknown=", 0) == 0)
            policy.allow_unknown_ = (line[14] == '1') ? 1u : 0u;
    }
    return policy;
}

// ── ProcessMessage ─────────────────────────────────────────────────────────────

void PkgSigningService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                       const XBusMessage& msg) noexcept {
    XBusMessage resp = msg;

    auto send_status = [&](bool ok, const std::string& text) {
        PkgSigningStatusResponse sr{};
        sr.success_ = ok ? 1u : 0u;
        std::strncpy(sr.message_, text.c_str(), sizeof(sr.message_) - 1);
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &sr, sizeof(sr));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
    };

    switch (static_cast<PackageSigningOpcode>(msg.opcode_)) {

    // ── ImportKey ────────────────────────────────────────────────────────────
    case PackageSigningOpcode::ImportKey: {
        PkgKeyImportRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        std::string src(req.path_, strnlen(req.path_, sizeof(req.path_)));

        if (src.empty() || !fsn::exists(src)) {
            send_status(false, "Key file not found: " + src);
            break;
        }

        std::string kdir = keysDir();
        try { fs::create_directories(kdir); }
        catch (...) { send_status(false, "Cannot create trust directory"); break; }

        // Detect key type from extension or first line
        std::string ext = fs::path(src).extension().string();
        bool is_minisign = (ext == ".pub");
        bool is_gpg = (!is_minisign && (ext == ".asc" || ext == ".gpg" || ext == ".pgp"));
        if (!is_minisign && !is_gpg) {
            std::ifstream f(src);
            std::string fl;
            std::getline(f, fl);
            is_minisign = (fl.find("untrusted comment") != std::string::npos);
            is_gpg      = (fl.find("-----BEGIN PGP") != std::string::npos);
            if (!is_minisign && !is_gpg) {
                send_status(false, "Unrecognized key format (need .pub, .asc, or .gpg)");
                break;
            }
        }

        // Unique filename: timestamp-based
        // (Two within a second: the second was written over the first.)
        std::string ts = std::to_string(std::time(nullptr));
        const auto taken = [&](const std::string& number) {
            std::error_code no;
            for (fs::directory_iterator it(kdir, no), end; !no && it != end; it.increment(no)) {
                const std::string stem = it->path().stem().string();
                if (stem.substr(0, stem.find('_')) == number) return true;
            }
            return false;
        };
        if (const std::string first = ts; taken(ts))
            for (int n = 2; taken(ts = first + "-" + std::to_string(n));) ++n;
        std::string dest_name = is_minisign ? ts + ".pub" : ts + "_" + fs::path(src).stem().string().substr(0, 200) + ".asc";
        fs::path dest = fs::path(kdir) / dest_name;

        try {
            fs::copy_file(src, dest, fs::copy_options::overwrite_existing);
        } catch (const std::exception& ex) {
            send_status(false, std::string("Copy failed: ") + ex.what());
            break;
        }

        auto [fp, lbl] = parsePubKey(dest);

        std::cout << "[PkgSigning] Imported key: " << lbl << " (" << fp << ")\n";
        broadcastChanged();
        send_status(true, "Key imported: " + (lbl.empty() ? dest_name : lbl));
        break;
    }

    // ── RemoveKey ────────────────────────────────────────────────────────────
    case PackageSigningOpcode::RemoveKey: {
        PkgKeyIdRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.fingerprint_[sizeof(req.fingerprint_) - 1] = '\0';
        std::string fp(req.fingerprint_, strnlen(req.fingerprint_, sizeof(req.fingerprint_)));

        std::string kdir = keysDir();
        bool removed = false;
        try {
            if (fs::exists(kdir)) {
                for (const auto& e : fs::directory_iterator(kdir)) {
                    if (!e.is_regular_file()) continue;
                    std::string stem = e.path().stem().string();
                    auto [efp, lbl] = parsePubKey(e.path());
                    if (!fp.empty() && (stem == fp || efp == fp)) {
                        fs::remove(e.path());
                        removed = true;
                        break;
                    }
                }
            }
        } catch (...) {}

        if (removed) broadcastChanged();
        send_status(removed, removed ? "Key removed." : "Key not found: " + fp);
        break;
    }

    // ── ListKeys ─────────────────────────────────────────────────────────────
    case PackageSigningOpcode::ListKeys: {
        PkgKeyPageRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        std::string kdir = keysDir();
        std::vector<fs::path> files;
        try {
            if (fs::exists(kdir)) {
                for (const auto& e : fs::directory_iterator(kdir)) {
                    if (e.is_regular_file()) files.push_back(e.path());
                }
            }
        } catch (...) {}
        std::sort(files.begin(), files.end());

        constexpr uint32_t kPage = 3;
        uint32_t total  = static_cast<uint32_t>(files.size());
        uint32_t offset = req.page_ * kPage;

        PkgKeyListPage lp{};
        lp.page_     = req.page_;
        lp.total_    = total;
        lp.has_more_ = (offset + kPage < total) ? 1u : 0u;

        for (uint32_t i = offset; i < total && lp.count_ < kPage; ++i) {
            auto [fp, lbl] = parsePubKey(files[i]);
            std::string ext = files[i].extension().string();
            const char* type = (ext == ".pub") ? "ms" : "gpg";

            PkgKeyEntry& ke = lp.entries_[lp.count_++];
            std::strncpy(ke.fingerprint_, fp.c_str(),  sizeof(ke.fingerprint_) - 1);
            shared::personal::put(ke.name_, lbl);
            std::strncpy(ke.type_,        type,        sizeof(ke.type_)        - 1);
        }

        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &lp, sizeof(lp));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    // ── SetPolicy ────────────────────────────────────────────────────────────
    case PackageSigningOpcode::SetPolicy: {
        PkgSigningPolicy policy{};
        std::memcpy(&policy, msg.payload_, sizeof(policy));

        std::string tdir = trustDir();
        try { fs::create_directories(tdir); } catch (...) {}

        // (Beside it first: a full disk left it empty, which asks for no signature, and it said
        // it was done.)
        const std::string to = tdir + "/policy", next = to + ".new";
        std::ofstream f(next, std::ios::trunc);
        f << "require_signed=" << policy.require_signed_ << "\n";
        f << "allow_unknown=" << policy.allow_unknown_ << "\n";
        f.close();
        if (f.fail() || std::rename(next.c_str(), to.c_str()) != 0) {
            (void)::unlink(next.c_str());
            send_status(false, "The change couldn't be saved. Is the disk full?");
            break;
        }
        std::cout << "[PkgSigning] Policy: require_signed=" << policy.require_signed_
                  << " allow_unknown=" << policy.allow_unknown_ << "\n";
        broadcastChanged();
        send_status(true, "Policy updated.");
        break;
    }

    // ── GetPolicy ────────────────────────────────────────────────────────────
    case PackageSigningOpcode::GetPolicy: {
        auto policy = GetPolicy();
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &policy, sizeof(policy));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    default:
        std::cerr << "[PkgSigning] Unknown opcode 0x"
                  << std::hex << msg.opcode_ << std::dec << "\n";
        break;
    }
}

} // namespace fbx::xserver
