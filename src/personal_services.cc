#include "xserver/personal_services.h"
#include "xserver/totp.h"
#include "xserver/config_service.h"
#include "xserver/lock_service.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace fbx::xserver {

namespace {

using namespace svc;
using userfiles::homeDir;
using userfiles::readFile;
using userfiles::writeFileAtomic;

// ── TOTP ─────────────────────────────────────────────────────────────────────

// Secrets: only trust a regular file the user owns that nobody else can read.
std::vector<totp::Account> totpAccounts() {
    std::string path = homeDir() + "/.config/freebsdx/totp";
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return {};
    if (!S_ISREG(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 077)) {
        LOG_WARN("TotpService: ignoring {} — must be a file you own with mode 0600", path);
        return {};
    }
    auto text = readFile(path);
    return text ? totp::parseFile(*text) : std::vector<totp::Account>{};
}

// ── Screen lock ──────────────────────────────────────────────────────────────

constexpr uint32_t kDefaultLockTimeout = 10 * 60;

shared::ScreenLockPolicy screenLockPolicy() {
    shared::ScreenLockPolicy p{};
    uint32_t live = LockService::keptTimeoutSeconds();
    p.enabled_          = live > 0 ? 1u : 0u;
    // The chosen timeout survives turning auto-lock off and on again.
    p.timeout_seconds_  = live > 0 ? live
                        : static_cast<uint32_t>(std::strtoul(
                              ConfigService::get("screenlock.timeout", std::to_string(kDefaultLockTimeout)).c_str(),
                              nullptr, 10));
    p.require_password_ = 1;
    p.lock_on_sleep_    = 1;   // PowerService locks before suspend/hibernate
    p.background_       = ConfigService::get("lock.background") == "matrix" ? 2u : 1u;
    return p;
}

}  // namespace

// ── TotpService ──────────────────────────────────────────────────────────────

void TotpService::handleMessage(const shared::XBusMessage& msg,
                                std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::TotpOpcode;
    constexpr const char* kName = "com.freebsdx.Totp";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListAccounts: {
        auto accounts = totpAccounts();
        uint32_t page = readPage(msg);
        shared::TotpAccountPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(accounts.size());
        if (page < accounts.size()) {
            const auto& a = accounts[page];
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < accounts.size() ? 1u : 0u;
            std::strncpy(pg.id_, totp::accountId(a).c_str(), sizeof(pg.id_) - 1);
            std::strncpy(pg.issuer_, a.issuer.c_str(), sizeof(pg.issuer_) - 1);
            std::strncpy(pg.account_, a.account.c_str(), sizeof(pg.account_) - 1);
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::GetCode: {
        shared::TotpCodeRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.id_[sizeof(req.id_) - 1] = '\0';
        shared::TotpCodeResponse rsp{};
        std::time_t now = std::time(nullptr);
        for (const auto& a : totpAccounts()) {
            if (totp::accountId(a) != req.id_) continue;
            std::strncpy(rsp.code_, totp::code(a, now).c_str(), sizeof(rsp.code_) - 1);
            rsp.seconds_remaining_ = totp::secondsRemaining(a, now);
            break;
        }
        reply(msg, client, kName, msg.opcode_, &rsp);
        break;
    }
    default: break;
    }
}

// ── ScreenLockService ────────────────────────────────────────────────────────

void ScreenLockService::init() noexcept {
    // Only touch LockService if a policy was ever saved; otherwise keep its
    // built-in default.
    std::string enabled = ConfigService::get("screenlock.enabled");
    if (enabled.empty()) return;
    uint32_t timeout = static_cast<uint32_t>(std::strtoul(
        ConfigService::get("screenlock.timeout", std::to_string(kDefaultLockTimeout)).c_str(), nullptr, 10));
    LockService::setTimeoutSeconds(enabled == "1" ? timeout : 0);
}

void ScreenLockService::handleMessage(const shared::XBusMessage& msg,
                                      std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ScreenLockOpcode;
    constexpr const char* kName = "com.freebsdx.ScreenLock";
    switch (static_cast<O>(msg.opcode_)) {
    case O::GetPolicy: {
        auto p = screenLockPolicy();
        reply(msg, client, kName, msg.opcode_, &p);
        break;
    }
    case O::SetPolicy: {
        shared::ScreenLockPolicy req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        // 0 means "never" in the contract; clamp the rest to 30 s .. 24 h.
        bool on = req.enabled_ != 0 && req.timeout_seconds_ != 0;
        uint32_t t = req.timeout_seconds_ == 0 ? kDefaultLockTimeout
                   : std::clamp<uint32_t>(req.timeout_seconds_, 30, 24 * 3600);
        ConfigService::set("screenlock.enabled", on ? "1" : "0");
        ConfigService::set("screenlock.timeout", std::to_string(t));
        LockService::setTimeoutSeconds(on ? t : 0);
        if (req.background_ == 1 || req.background_ == 2)
            ConfigService::set("lock.background", req.background_ == 2 ? "matrix" : "wallpaper");
        if (req.require_password_ == 0 || req.lock_on_sleep_ == 0)
            LOG_INFO("ScreenLockService: the lock screen always asks for the password and always locks before sleep");
        ack(msg, client, kName);
        auto p = screenLockPolicy();
        broadcast(kName, static_cast<uint32_t>(O::PolicyChanged), &p);
        break;
    }
    case O::LockNow:
        LockService::lock("Lock, from the menu");
        ack(msg, client, kName);
        break;
    default: break;
    }
}

}  // namespace fbx::xserver
