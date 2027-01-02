#include "xserver/pin.h"
#include "xserver/peer_identity.h"
#include "xserver/xbus_socket_path.h"
#include "xserver/login_service.h"
#include "xserver/desktop_owner.h"
#include "xserver/locale_service.h"
#include "xserver/end_later.h"
#include "xserver/spawn_util.h"
#include "xserver/auth_helper.h"
#include "xserver/auth_throttle.h"
#include "xserver/login_people.h"
#include "xserver/first_person.h"
#include "xserver/system_mark.h"
#include "xserver/compositor_state.h"
#include "xserver/security_events_service.h"
#include "xserver/xsessiond_session.h"
#include "xserver/ipc_socket.h"
#include <sys/time.h>
#include <sys/sysctl.h>
#include "xserver/config_service.h"
#include "shared/event_log.h"
#include "shared/personal_data.h"
#include <security/pam_appl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <strings.h>
#include <vector>
#include <algorithm>
#include <string_view>
#include <thread>
#include <chrono>

namespace fbx::xserver {

std::atomic<bool>           LoginService::greeter_active_{false};
std::mutex                  LoginService::state_mutex_;
std::weak_ptr<IpcSocket>    LoginService::greeter_client_;
pid_t                       LoginService::greeter_pid_ = -1;
std::function<void()>       LoginService::shell_spawner_;
std::function<void()>       LoginService::hand_over_;
std::atomic<bool>           LoginService::asking_who_{false};

namespace {
std::string firstPage() { return spawn::firstExecutable({peer::ownDirectory() + "installer", "/usr/local/bin/installer"}); }
// Recovery's "Remove everything" left its mark, and nobody has an account since.
// (Headless tests have made-up people and a mark of their own.)
bool nobodyYet() {
    const char* people = compositor::g_headless ? std::getenv("FBX_TEST_PASSWD") : nullptr;
    const char* mark = compositor::g_headless ? std::getenv("FBX_TEST_NEW_COMPUTER") : nullptr;
    const bool marked = mark ? systemMarked(mark, ::geteuid()) : systemMarked(std::string(recovery::kNewComputer).c_str());
    if (!marked) return false;
    std::ifstream f(people ? people : "/etc/passwd");
    return f && firstperson::nobodyYet(marked, accounts::readPasswd(std::string{std::istreambuf_iterator<char>(f), {}}));
}
}  // namespace
std::unique_ptr<XsessiondSession> LoginService::active_session_;

void LoginService::setShellSpawner(std::function<void()> fn) noexcept {
    shell_spawner_ = std::move(fn);
}

// ── PAM ──────────────────────────────────────────────────────────────────────

struct PamData { const char* password; };

static int pam_conv_fn(int num_msg, const struct pam_message** msgs,
                       struct pam_response** resps, void* appdata) {
    auto* pd = static_cast<PamData*>(appdata);
    auto* r = static_cast<struct pam_response*>(
        calloc(static_cast<size_t>(num_msg), sizeof(struct pam_response)));
    if (!r) return PAM_BUF_ERR;
    for (int i = 0; i < num_msg; ++i) {
        if (msgs[i]->msg_style == PAM_PROMPT_ECHO_OFF ||
            msgs[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            r[i].resp = strdup(pd->password);
        }
    }
    *resps = r;
    return PAM_SUCCESS;
}

// Shared full-chain password check (declared in auth_helper.h). Both the login
// greeter and the screen locker route through this so they enforce identical
// policy — notably pam_acct_mgmt on the in-process fallback, which login's old
// inline path skipped (a disabled/expired account could have logged in).
bool pamAuthenticateFull(const char* service, const char* user,
                         const char* password) noexcept {
    // The xsessiond daemon does PAM as root, keeping the compositor
    // unprivileged. Without it, fall back to in-process PAM (below), which
    // only works when the compositor itself runs as root.
    if (int s = authViaXsessiond(user, password); s >= 0) return s == 1;
    if (::geteuid() != 0)
        std::cerr << "[auth] xsessiond unreachable and not root: PAM can't read the "
                     "password database (start xsessiond)\n";

    PamData pd{password};
    struct pam_conv conv{pam_conv_fn, &pd};
    pam_handle_t* pamh = nullptr;
    if (pam_start(service, user, &conv, &pamh) != PAM_SUCCESS) return false;
    int ret = pam_authenticate(pamh, 0);
    if (ret == PAM_SUCCESS) ret = pam_acct_mgmt(pamh, 0);  // reject disabled/expired
    pam_end(pamh, ret);
    return ret == PAM_SUCCESS;
}

bool LoginService::pamAuthenticate(const char* user, const char* password) noexcept {
    return pamAuthenticateFull("freebsdx", user, password);
}

// ── User list from /etc/passwd ────────────────────────────────────────────────

void LoginService::listUsers(std::shared_ptr<IpcSocket> client) noexcept {
    using namespace shared;
    struct Entry { std::string username; std::string display; };
    std::vector<Entry> users;

    // (Headless tests list made-up people, never this computer's: FBX_TEST_PASSWD.)
    const char* test_passwd = compositor::g_headless ? std::getenv("FBX_TEST_PASSWD") : nullptr;
    // A desktop started by hand is offered to the one who started it alone (desktop_owner.h).
    // (A test's made-up people are all shown, or those of the number it says: FBX_TEST_OWNER.
    // What a password opens is not the test's to say, see Authenticate.)
    const char* test_owner = test_passwd ? std::getenv("FBX_TEST_OWNER") : nullptr;
    const bool everybody = test_passwd && !test_owner;
    const uint32_t mine = test_owner ? static_cast<uint32_t>(std::strtoul(test_owner, nullptr, 10)) : static_cast<uint32_t>(::geteuid());
    FILE* fp = fopen(test_passwd ? test_passwd : "/etc/passwd", "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            // username:x:uid:gid:gecos:home:shell (strtok would skip an empty field)
            std::vector<std::string> f;
            std::string_view rest(line);
            while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r')) rest.remove_suffix(1);
            for (size_t at; (at = rest.find(':')) != std::string_view::npos; rest.remove_prefix(at + 1)) f.emplace_back(rest.substr(0, at));
            f.emplace_back(rest);
            if (f.size() < 7 || f[0].empty() || f[0][0] == '#') continue;
            if (!signsIn(f[2], f[6])) continue;
            if (!everybody && !owner::isOffered(static_cast<bool>(hand_over_), f[2], mine)) continue;
            std::string display = f[4].substr(0, f[4].find(','));   // (GECOS: the name, then more)
            users.push_back({f[0], display.empty() ? f[0] : display});
        }
        fclose(fp);
    }

    // Fallback: if no UID-≥1000 users found (minimal install), add current user
    if (users.empty()) {
        const char* u = getenv("USER");
        if (!u) u = "user";
        users.push_back({u, u});
    }

    // Who has a desktop open behind (switching user): the sign-in screen marks them.
    const std::vector<std::string> signed_in = hand_over_ ? signedInViaXsessiond() : std::vector<std::string>{};
    uint32_t total = static_cast<uint32_t>(users.size());
    for (uint32_t i = 0; i < total; ++i) {
        XBusMessage resp{};
        resp.magic_ = XBUS_MAGIC;
        std::strncpy(resp.service_name_, "com.freebsdx.Login", sizeof(resp.service_name_) - 1);
        resp.opcode_ = static_cast<uint32_t>(LoginOpcode::UsersPage);
        LoginUsersPage pg{};
        pg.page_  = i;
        pg.total_ = total;
        pg.valid_ = 1;
        std::strncpy(pg.username_,     users[i].username.c_str(), sizeof(pg.username_) - 1);
        shared::personal::put(pg.display_name_, users[i].display);   // (whole letters)
        pg.signed_in_ = std::ranges::find(signed_in, users[i].username) != signed_in.end() ? 1 : 0;
        std::memcpy(resp.payload_, &pg, sizeof(pg));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
    }

    // Sentinel page: valid_=0 signals end-of-list
    XBusMessage end_resp{};
    end_resp.magic_ = XBUS_MAGIC;
    std::strncpy(end_resp.service_name_, "com.freebsdx.Login", sizeof(end_resp.service_name_) - 1);
    end_resp.opcode_ = static_cast<uint32_t>(LoginOpcode::UsersPage);
    LoginUsersPage end_pg{};
    end_pg.page_  = total;
    end_pg.total_ = total;
    end_pg.valid_ = 0;
    std::memcpy(end_resp.payload_, &end_pg, sizeof(end_pg));
    (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&end_resp), sizeof(end_resp)});
}

// ── Session start ─────────────────────────────────────────────────────────────

void LoginService::startSession(const char* username) noexcept {
    std::cout << "[LoginService] Authentication succeeded for user: " << username << "\n";
    fbx::event::info(std::string("Signed in: ") + username);
    compositor::startReached("signed in");
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        greeter_active_ = false;
        greeter_client_.reset();
    }
    spawn::endLater(std::exchange(greeter_pid_, -1));
    // Set USER env so xshell / apps see the authenticated user
    setenv("USER", username, 1);
    if (shell_spawner_) shell_spawner_();
}

// Whether the start-up sound is to be played now: it's on (Settings > Sound), and hasn't
// been since the computer started. When it started is kept with the setting, so a desktop
// started again the same day stays quiet.
static bool startupSoundDue() noexcept {
    if (ConfigService::get("audio.startup_sound", "1") == "0") return false;
    struct timeval boot{};
    size_t len = sizeof(boot);
    if (::sysctlbyname("kern.boottime", &boot, &len, nullptr, 0) != 0) return false;
    const std::string now = std::to_string(static_cast<long long>(boot.tv_sec));
    if (ConfigService::get("audio.startup_sound_boot", "") == now) return false;
    ConfigService::set("audio.startup_sound_boot", now);
    return true;
}

// ── Spawn greeter ─────────────────────────────────────────────────────────────

void LoginService::decidePage() noexcept {
    asking_who_ = nobodyYet() && !firstPage().empty();
    if (asking_who_) fbx::event::info("Nobody uses this computer yet: asking who will");
}

void LoginService::spawnGreeter() noexcept {
    std::cout << "[LoginService] Spawning xlogin greeter...\n";
    greeter_active_ = true;
    // posix_spawn, not fork + setenv (unsafe after fork here; a hang left the
    // login screen missing — spawn_util.h). The greeter next to this binary.
    decidePage();
    greeter_pid_ = spawn::start(
        asking_who_ ? firstPage() : spawn::firstExecutable({peer::ownDirectory() + "xlogin", "/usr/local/bin/xlogin"}), asking_who_ ? "installer" : "xlogin",
        asking_who_ ? std::vector<std::string>{"--new-computer"} : std::vector<std::string>{},
        {.env = {{"XBUS_SOCKET", xbusSocket()}, {"FBX_LOCALE", LocaleService::currentLocale()}}});   // (in the desktop's language)
    if (greeter_pid_ < 0) {
        // No greeter binary: straight to the shell (dev workflow without xlogin).
        std::cerr << "[LoginService] no xlogin greeter found — starting the shell directly\n";
        greeter_active_ = false;
        if (shell_spawner_) shell_spawner_();
        return;
    }
    // If xlogin exits immediately (binary not found or crashes at startup),
    // skip straight to the shell — allows dev workflow without xlogin installed.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    int status = 0;
    if (waitpid(greeter_pid_, &status, WNOHANG) > 0 &&
        WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        std::cout << "[LoginService] Greeter unavailable — auto-spawning shell\n";
        greeter_active_ = false;
        greeter_pid_ = -1;
        if (shell_spawner_) shell_spawner_();
    }
}

// ── endSession ────────────────────────────────────────────────────────────────

void LoginService::endSession() noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    // Dropping the xsessiond session records the utmpx logout and closes the PAM
    // session for the user. spawnGreeter() (called by the logout path) re-arms
    // greeter_active_ and shows the login screen again.
    active_session_.reset();
    std::cout << "[LoginService] Desktop session ended\n";
    fbx::event::info("Signed out");
}

// ── isGreeterActive / greeterClient ──────────────────────────────────────────

bool LoginService::isGreeterActive() noexcept {
    return greeter_active_.load();
}

std::shared_ptr<IpcSocket> LoginService::greeterClient() noexcept {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return greeter_client_.lock();
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

bool LoginService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                  const shared::XBusMessage& msg) noexcept {
    using namespace shared;
    if (std::strncmp(msg.service_name_, "com.freebsdx.Login",
                     sizeof(msg.service_name_)) != 0)
        return false;

    XBusMessage resp = msg;

    switch (static_cast<LoginOpcode>(msg.opcode_)) {

    case LoginOpcode::Register: {
        std::lock_guard<std::mutex> lk(state_mutex_);
        greeter_client_ = client;
        std::cout << "[LoginService] Greeter registered\n";
        // The sound at start-up: for the first sign-in screen since the computer started
        // (not one after signing out, nor a desktop started again), unless it's switched off.
        const uint32_t sound = startupSoundDue() ? 1u : 0u;
        if (sound) std::cout << "[LoginService] The start-up sound is asked for\n";
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        std::memcpy(resp.payload_, &sound, sizeof(sound));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        break;
    }

    case LoginOpcode::FirstDone:
        // To the real sign-in screen: a new one, in the language and with the keys chosen.
        if (!asking_who_ || greeterClient() != client || nobodyYet()) break;
        fbx::event::info("The computer has its first person");
        if (hand_over_) { hand_over_(); break; }
        if (greeter_pid_ > 0) { ::kill(greeter_pid_, SIGTERM); ::waitpid(greeter_pid_, nullptr, 0); greeter_pid_ = -1; }
        spawnGreeter();
        break;

    case LoginOpcode::ListUsers:
        listUsers(client);
        break;

    case LoginOpcode::AuthenticatePin: {
        // A PIN in place of the password (pin.h), on xsessiond's sign-in screen only: xsessiond
        // checks it (and says when it may not be tried: after a restart, 5 wrong, a week) and
        // starts the desktop. Its own wait after wrong ones is xsessiond's, not the throttle's.
        namespace pn = fbx::xserver::pin;
        LoginAuthRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.username_[sizeof(req.username_) - 1] = req.password_[sizeof(req.password_) - 1] = '\0';
        const std::string user = req.username_;
        std::string pin = req.password_;
        ::explicit_bzero(&req, sizeof(req));
        LoginAuthResult result{};
        result.pin_ = pn::answer({pn::May::NotSet, 0});
        int launched = 0;
        if (hand_over_ && client == greeterClient() && pn::fitLogin(user)) {
            if (pin.empty()) result.pin_ = pinViaXsessiond(user.c_str(), "");
            else launched = launchViaXsessiondPin(user.c_str(), pin.c_str(), result.pin_);
        }
        const bool tried = !pin.empty();
        ::explicit_bzero(pin.data(), pin.size());
        const bool ok = launched == 1, too_many = launched == kTooManySignedIn;
        if (tried) {
            SecurityEventsService::record(ok ? "login" : "fail", user, "local-pin", ok);
            if (too_many) fbx::event::warn("No desktop for " + user + ": as many are signed in as may be");
            else if (!ok && result.pin_ != pn::kRight) fbx::event::warn("Sign-in refused for " + user + ": wrong PIN, or the password is needed");
        }
        result.success_ = ok ? 1u : 0u;
        result.too_many_ = too_many ? 1u : 0u;
        if (ok) std::strncpy(result.username_, user.c_str(), sizeof(result.username_) - 1);
        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        resp.opcode_ = static_cast<uint32_t>(LoginOpcode::AuthResult);
        std::memcpy(resp.payload_, &result, sizeof(result));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        if (ok) {
            std::cout << "[LoginService] " << user << " signed in with their PIN: their desktop is xsessiond's to start\n";
            fbx::event::info("Signed in: " + user + " (their own desktop, by PIN)");
            hand_over_();
        }
        break;
    }

    case LoginOpcode::Authenticate: {
        LoginAuthRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        char saved_user[sizeof(req.username_)];
        std::strncpy(saved_user, req.username_, sizeof(saved_user) - 1);
        saved_user[sizeof(saved_user) - 1] = '\0';

        // Brute-force throttle: reject (without touching PAM) if this account is
        // backing off or locked out from prior failures.
        auto& throttle = AuthThrottle::global();
        const auto now = std::chrono::steady_clock::now();
        auto gate = throttle.check(saved_user, now);
        bool ok = false, too_many = false;
        // Another account than the one this desktop runs as: it isn't theirs to open, even
        // with the right password, which isn't looked at.
        const bool theirs = owner::mayOpen(static_cast<bool>(hand_over_), owner::numberOf(saved_user), static_cast<uint32_t>(::geteuid()));
        if (!theirs) {
            fbx::event::warn(std::string("Sign-in refused for ") + saved_user + ": this desktop was started by another account");
            SecurityEventsService::record("fail", saved_user, "local", false);
        } else if (gate.allowed) {
            // The sign-in screen of xsessiond's: the password checked by it, and
            // the desktop started by it (as that person), not here.
            const int launched = hand_over_ ? launchViaXsessiond(req.username_, req.password_) : 0;
            too_many = launched == kTooManySignedIn;
            ok = hand_over_ ? launched == 1 : pamAuthenticate(req.username_, req.password_);
            if (ok || too_many) throttle.recordSuccess(saved_user);   // (the password was right)
            else    throttle.recordFailure(saved_user, now);
            SecurityEventsService::record(ok ? "login" : "fail", saved_user, "local", ok);
            if (too_many) fbx::event::warn(std::string("No desktop for ") + saved_user + ": as many are signed in as may be");
            else if (!ok) fbx::event::warn(std::string("Sign-in refused for ") + saved_user + ": wrong password");
        } else {
            fbx::event::warn(std::string("Sign-in refused for ") + saved_user
                             + (gate.locked_out ? ": locked out for a while" : ": too many tries, wait a moment"));
            std::cout << "[LoginService] throttled "
                      << (gate.locked_out ? "(locked out) " : "(backing off) ")
                      << saved_user << " — retry in " << gate.retry_after_s << "s\n";
            SecurityEventsService::record(gate.locked_out ? "lockout" : "throttle",
                                          saved_user, "local", false);
        }

        // Best-effort: open a real login session in xsessiond (PAM session +
        // utmpx) while we still hold the password. Kept alive for the desktop
        // session's lifetime; null if the daemon isn't running, in which case
        // login proceeds exactly as before (just without login accounting).
        if (ok && !hand_over_) {
            active_session_ = XsessiondSession::open(saved_user, req.password_, getpid());
        }

        explicit_bzero(req.password_, sizeof(req.password_));

        LoginAuthResult result{};
        result.success_ = ok ? 1u : 0u;
        result.too_many_ = too_many ? 1u : 0u;
        if (ok) std::strncpy(result.username_, saved_user, sizeof(result.username_) - 1);
        // Refused: how long till the next try is taken (also after a wrong password).
        if (const auto next = gate.allowed && !ok ? throttle.check(saved_user, now) : gate; !ok && !next.allowed) {
            result.locked_out_    = next.locked_out ? 1u : 0u;
            result.retry_after_s_ = next.retry_after_s;
        }

        std::memset(resp.payload_, 0, sizeof(resp.payload_));
        resp.opcode_ = static_cast<uint32_t>(LoginOpcode::AuthResult);
        std::memcpy(resp.payload_, &result, sizeof(result));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});

        if (ok && hand_over_) {
            std::cout << "[LoginService] " << saved_user << " signed in: their desktop is xsessiond's to start\n";
            fbx::event::info(std::string("Signed in: ") + saved_user + " (their own desktop)");
            hand_over_();
        } else if (ok) startSession(saved_user);
        else std::cout << "[LoginService] Authentication failed for: " << saved_user << "\n";
        break;
    }

    default:
        std::cerr << "[LoginService] Unknown opcode: 0x" << std::hex << msg.opcode_ << "\n";
        break;
    }
    return true;
}

} // namespace fbx::xserver
