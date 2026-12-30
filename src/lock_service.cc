#include "xserver/xbus_socket_path.h"
#include "xserver/lock_service.h"
#include "xserver/locale_service.h"
#include "xserver/end_later.h"
#include "xserver/spawn_util.h"
#include "xserver/auth_helper.h"
#include "xserver/config_service.h"
#include "xserver/peer_identity.h"
#include "xserver/auth_throttle.h"
#include "xserver/aside.h"
#include "xserver/pin.h"
#include "xserver/security_events_service.h"
#include "shared/event_log.h"
#include <chrono>
#include <iostream>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

// ── Static state ──────────────────────────────────────────────────────────────

std::atomic<bool>     LockService::locked_{false};
std::atomic<uint32_t> LockService::timeout_seconds_{10 * 60}; // 10 min default
std::atomic<bool>     LockService::for_now_{false};
std::mutex            LockService::state_mutex_;
std::weak_ptr<IpcSocket> LockService::lockscreen_client_;
std::mutex            LockService::spawn_mutex_;
pid_t                 LockService::lockscreen_pid_{-1};

// Whose session this is: the account the compositor (and all its apps) run as. Only
// that account's password opens its screen, whatever name the lock screen sends.
static std::string sessionUser() {
    passwd is{}, *pw = nullptr;
    char room[2048];                                             // (not getpwuid: it's asked on the password's thread)
    return ::getpwuid_r(::geteuid(), &is, room, sizeof(room), &pw) == 0 && pw && pw->pw_name ? pw->pw_name : "";
}

bool LockService::pamAuthenticate(const char* user, const char* password) noexcept {
    // Shared full chain (xsessiond → in-process PAM w/ pam_acct_mgmt) — identical policy to the login greeter. See auth_helper.h.
    return pamAuthenticateFull("freebsdx", user, password);
}

// ── Spawn / kill lockscreen ───────────────────────────────────────────────────

void LockService::spawn_lockscreen() noexcept {
    // posix_spawn, not fork + setenv (unsafe after fork in this multi-threaded
    // process; it could deadlock and leave the screen unlocked — spawn_util.h).
    const pid_t pid = spawn::start(
        spawn::firstExecutable({peer::ownDirectory() + "lockscreen", "/usr/local/bin/lockscreen"}), "lockscreen", {},
                {.env = {{"XBUS_SOCKET", xbusSocket()}, {"FBX_LOCALE", LocaleService::currentLocale()}}});   // (in the desktop's language)
    if (pid < 0) std::cerr << "[LockService] couldn't start the lock screen\n";
    lockscreen_pid_ = pid;
}

// ── Public API ────────────────────────────────────────────────────────────────

bool LockService::isLocked() noexcept { return locked_.load(); }

uint32_t LockService::timeoutSeconds() noexcept { return timeout_seconds_.load(); }
void LockService::setTimeoutSeconds(uint32_t seconds) noexcept {
    for_now_ = false;
    timeout_seconds_.store(seconds);
}
uint32_t LockService::keptTimeoutSeconds() noexcept {
    if (!for_now_) return timeout_seconds_.load();
    if (ConfigService::get("screenlock.enabled", "1") != "1") return 0;
    return static_cast<uint32_t>(std::strtoul(ConfigService::get("screenlock.timeout", "600").c_str(), nullptr, 10));
}

std::shared_ptr<IpcSocket> LockService::lockscreenClient() noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return lockscreen_client_.lock();
}

void LockService::lock(const char* why) noexcept {
    {
        std::lock_guard<std::mutex> one(spawn_mutex_);
        if (locked_.exchange(true)) return;
        fbx::event::info(std::string("Screen locked (") + why + ")");
        spawn_lockscreen();
    }
    broadcastState();
}

void LockService::unlock(const char* how) noexcept {
    {
        std::lock_guard<std::mutex> one(spawn_mutex_);
        if (!locked_.exchange(false)) return;
        fbx::event::info(std::string("Screen unlocked (") + how + ")");

        // Kill the lock screen process
        spawn::endLater(std::exchange(lockscreen_pid_, -1));
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        lockscreen_client_.reset();
    }
    broadcastState();
}

// The lock screen is what stands between the session and whoever's at the keyboard: if
// it's gone while the screen is locked, another is started (the compositor shows
// nothing and delivers nothing meanwhile).
void LockService::tick() noexcept {
    if (!locked_.load()) return;
    std::lock_guard<std::mutex> one(spawn_mutex_);
    if (!locked_.load()) return;                                 // (unlocked just now)
    if (lockscreen_pid_ > 0) {
        const pid_t r = ::waitpid(lockscreen_pid_, nullptr, WNOHANG);
        if (r == 0) return;                                      // running
        if (r < 0 && ::kill(lockscreen_pid_, 0) == 0) return;    // (someone else's to reap)
    }
    fbx::event::warn("The lock screen ended while locked; starting another");
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        lockscreen_client_.reset();
    }
    spawn_lockscreen();
}

// ── Broadcast ─────────────────────────────────────────────────────────────────

void LockService::broadcastState() noexcept {
    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.Lock",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::LockOpcode::LockStateChanged);

    shared::LockState st{};
    st.locked_       = locked_.load() ? 1u : 0u;
    st.timeout_secs_ = timeout_seconds_.load();
    std::memcpy(msg.payload_, &st, sizeof(st));
    BroadcastXBusMessage(msg);
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

bool LockService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                  const shared::XBusMessage& msg) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Lock") != 0) return false;

    using namespace shared;
    XBusMessage response = msg;

    switch (static_cast<LockOpcode>(msg.opcode_)) {

    case LockOpcode::Lock: {
        lock(client && peer::isOneOf(client->fd(), {"xshell"}) ? "Lock, from Start" : "asked by an app");
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case LockOpcode::Unlock: {
        // Only the lock screen asks: anything else would be guessing passwords.
        if (!client || client != lockscreenClient()) {
            std::cerr << "[LockService] DENIED: Unlock from something that isn't the lock screen\n";
            LockState no{};
            no.locked_ = locked_.load() ? 1u : 0u;
            no.timeout_secs_ = timeout_seconds_.load();
            std::memset(response.payload_, 0, sizeof(response.payload_));
            std::memcpy(response.payload_, &no, sizeof(no));
            if (client) (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            break;
        }
        LockAuthRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.password_[sizeof(req.password_) - 1] = '\0';
        const std::string user = sessionUser();
        std::memset(req.username_, 0, sizeof(req.username_));
        std::strncpy(req.username_, user.c_str(), sizeof(req.username_) - 1);

        // Same brute-force throttle as the login greeter (shared instance), so a
        // lockout can't be sidestepped by attacking the lock screen instead.
        auto& throttle = AuthThrottle::global();
        const auto now = std::chrono::steady_clock::now();
        auto gate = throttle.check(req.username_, now);
        bool ok = false;
        if (gate.allowed) {
            ok = !user.empty() && pamAuthenticate(req.username_, req.password_);
            if (ok) throttle.recordSuccess(req.username_);
            else    throttle.recordFailure(req.username_, now);
            SecurityEventsService::record(ok ? "unlock" : "fail", req.username_, "local", ok);
        } else {
            std::cerr << "[LockService] throttled unlock for " << req.username_
                      << " — retry in " << gate.retry_after_s << "s\n";
            SecurityEventsService::record(gate.locked_out ? "lockout" : "throttle",
                                          req.username_, "local", false);
        }
        // Immediately zero the password from memory
        ::explicit_bzero(req.password_, sizeof(req.password_));

        LockState st{};
        st.timeout_secs_ = timeout_seconds_.load();
        // (On a thread of its own: the lock screen that asked may have ended meanwhile, and another
        // has come. The password was typed on the one before.)
        if (ok && client == lockscreenClient()) {
            unlock();
            st.locked_ = 0;
        } else {
            st.locked_ = locked_.load() ? 1u : 0u;
            // How long the screen should say to wait (the next try is refused till then).
            const auto next = gate.allowed ? throttle.check(req.username_, now) : gate;
            st.retry_after_s_ = next.allowed ? 0u : next.retry_after_s;
            st.locked_out_ = next.locked_out ? 1u : 0u;
            if (ok) std::cerr << "[LockService] the lock screen that asked is gone: still locked\n";
            else fbx::event::warn(next.locked_out ? "Unlock refused: wrong password, locked out for a while"
                                                  : "Unlock refused: wrong password");
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case LockOpcode::UnlockPin: {
        // The PIN in place of the password (pin.h): xsessiond keeps it and says whether it may
        // be tried (not after a restart, 5 wrong ones or a week without the password). Its hash
        // takes ~0.14 s, so the answer comes from a worker, never the loop.
        LockState no{};
        no.locked_ = locked_.load() ? 1u : 0u;
        no.timeout_secs_ = timeout_seconds_.load();
        no.pin_ = fbx::xserver::pin::answer({fbx::xserver::pin::May::NotSet, 0});
        if (!client || client != lockscreenClient()) {
            std::cerr << "[LockService] DENIED: UnlockPin from something that isn't the lock screen\n";
            std::memset(response.payload_, 0, sizeof(response.payload_));
            std::memcpy(response.payload_, &no, sizeof(no));
            if (client) (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
            break;
        }
        LockAuthRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.password_[sizeof(req.password_) - 1] = '\0';
        std::string pin = req.password_;
        ::explicit_bzero(&req, sizeof(req));
        const std::string user = sessionUser();
        const auto answer = [client, response, user, no](std::string p) {
            namespace pn = fbx::xserver::pin;
            const int32_t r = user.empty() ? no.pin_ : pinViaXsessiond(user.c_str(), p.c_str());
            const bool tried = !p.empty();
            ::explicit_bzero(p.data(), p.size());
            if (tried && r == pn::kRight && client != lockscreenClient()) {
                // (as with the password: the lock screen that asked has gone meanwhile)
                std::cerr << "[LockService] the lock screen that asked is gone: still locked\n";
            } else if (tried && r == pn::kRight) {
                SecurityEventsService::record("unlock", user, "local-pin", true);
                unlock("PIN");
            } else if (tried && pn::digitsOf(r) == 0) {
                const auto v = pn::fromAnswer(r);
                SecurityEventsService::record(v.may == pn::May::TooManyWrong ? "lockout" : "fail", user, "local-pin", false);
                if (r == pn::kWrong || v.may == pn::May::Wait || v.may == pn::May::TooManyWrong)
                    fbx::event::warn(v.may == pn::May::TooManyWrong ? "Unlock refused: wrong PIN, the password is needed now"
                                                                    : "Unlock refused: wrong PIN");
            }
            LockState st = no;
            st.locked_ = locked_.load() ? 1u : 0u;
            st.pin_ = r;
            XBusMessage out = response;
            std::memset(out.payload_, 0, sizeof(out.payload_));
            std::memcpy(out.payload_, &st, sizeof(st));
            (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
        };
        try {
            aside([answer, p = pin]() mutable { answer(std::move(p)); });
        } catch (...) {
            answer(pin);                          // (no thread to be had: here, then)
        }
        ::explicit_bzero(pin.data(), pin.size());
        break;
    }

    case LockOpcode::GetState: {
        LockState st{};
        st.locked_       = locked_.load() ? 1u : 0u;
        st.timeout_secs_ = timeout_seconds_.load();
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case LockOpcode::SetTimeout: {
        LockTimeoutRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const uint32_t own = keptTimeoutSeconds();
        if (req.how_long_ == static_cast<uint32_t>(HowLong::Back)) {
            setTimeoutSeconds(own);
        } else if (req.how_long_ == static_cast<uint32_t>(HowLong::ForNow)) {
            timeout_seconds_.store(own && (!req.seconds_ || own < req.seconds_) ? own : req.seconds_);
            for_now_ = true;
        } else {
            setTimeoutSeconds(req.seconds_);
            // Kept, as ScreenLock's policy is.
            ConfigService::set("screenlock.enabled", req.seconds_ ? "1" : "0");
            if (req.seconds_) ConfigService::set("screenlock.timeout", std::to_string(req.seconds_));
        }
        std::cout << "[LockService] Idle timeout set to " << timeout_seconds_.load() << " s\n";
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case LockOpcode::GetTimeout: {
        LockTimeoutRequest rep{};
        rep.seconds_ = timeout_seconds_.load();
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &rep, sizeof(rep));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case LockOpcode::Register: {
        // The lock screen says it's there: it gets all input while the screen is locked,
        // so nothing else may (it would be handed the password).
        if (!client || !peer::isOneOf(client->fd(), {"lockscreen"})) {
            std::cerr << "[LockService] DENIED: Register from something that isn't the lock screen\n";
            break;
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            lockscreen_client_ = client;
        }
        std::cout << "[LockService] Lock screen registered.\n";
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    default:
        return false;
    }

    return true;
}

} // namespace fbx::xserver
