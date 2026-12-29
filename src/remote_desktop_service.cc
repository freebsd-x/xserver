#include "xserver/xbus_reply.h"
#include "xserver/aside.h"
#include "xserver/headless_service.h"
#include "xserver/remote_desktop_service.h"
#include "xserver/rfb_encode.h"
#include "xserver/rfb_tls.h"
#include "xserver/toggle_store.h"
#include "shared/app_data.h"
#include <system_error>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include "xserver/cursor_glyphs.h"
#include "xserver/clipboard_service.h"
#include "xserver/clipboard_history_service.h"
#include "xserver/vnc_auth.h"
#include "xserver/vulkan_compositor.h"
#include "shared/protocol.h"
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <atomic>
#include <deque>
#include <mutex>
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <sys/time.h>
#include <poll.h>
#include <set>
#include <vector>
#include <cerrno>

// Forward-declare BroadcastXBusMessage from xbus_dispatcher.cc
namespace fbx::xserver {
    void BroadcastXBusMessage(const shared::XBusMessage& msg);
}

namespace fbx::xserver {

// ─── Static member definitions ────────────────────────────────────────────────

VulkanCompositor*                 RemoteDesktopService::comp_         = nullptr;
std::atomic<bool>                 RemoteDesktopService::running_{false};
std::atomic<uint32_t>             RemoteDesktopService::client_count_{0};
int                               RemoteDesktopService::listen_fd_    = -1;
std::thread                       RemoteDesktopService::accept_thread_;
std::string                       RemoteDesktopService::password_;
std::mutex                        RemoteDesktopService::password_mutex_;
std::mutex                        RemoteDesktopService::inject_mutex_;
std::deque<shared::InputMessage>  RemoteDesktopService::inject_queue_;
std::mutex                        RemoteDesktopService::picture_mutex_;
std::condition_variable           RemoteDesktopService::picture_taken_;
uint64_t                          RemoteDesktopService::pictures_asked_ = 0;
uint64_t                          RemoteDesktopService::pictures_taken_ = 0;
std::shared_ptr<RemoteDesktopService::Picture> RemoteDesktopService::picture_;

// Who's connected: a descriptor of our own for each, to end the connection with (the one its
// thread reads from is that thread's to close, and its number another's right after).
static std::mutex    g_clients_mutex;
static std::set<int> g_clients;

// 5900, on every address. A headless test's: its own port, to this computer alone.
// A headless test's screen of another size: the file FBX_TEST_VNC_SIZE names, once it's
// there, holds "width height", and that much of the picture is the screen. (A headless
// desktop's own size never changes.)
static void testSize(uint32_t& w, uint32_t& h) noexcept {
    const char* given = HeadlessService::isHeadless() ? std::getenv("FBX_TEST_VNC_SIZE") : nullptr;
    FILE* f = given ? std::fopen(given, "r") : nullptr;
    if (!f) return;
    unsigned tw = 0, th = 0;
    if (std::fscanf(f, "%u %u", &tw, &th) == 2 && tw != 0 && th != 0) {
        w = std::min(w, tw);
        h = std::min(h, th);
    }
    std::fclose(f);
}

static std::atomic<bool>& encryptedOnly() noexcept;

static uint16_t testPort() noexcept {
    const char* given = HeadlessService::isHeadless() ? std::getenv("FBX_TEST_VNC_PORT") : nullptr;
    return given ? static_cast<uint16_t>(std::atoi(given)) : uint16_t{0};
}

// ─── Helpers ─────────────────────────────────────────────────────────────────

// This visitor's encrypted channel, once it has one (each visitor has a thread of its own):
// what's read and written goes through it from then on.
static thread_local SSL* t_tls = nullptr;
namespace {
struct TlsEnd {   // (the socket isn't written to again: it's closed by then)
    ~TlsEnd() {
        if (t_tls) SSL_free(t_tls);
        t_tls = nullptr;
        ERR_clear_error();
    }
};
}  // namespace

// Some of what there is to read, up to n bytes: as ::read.
static ssize_t read_some(int fd, void* buf, size_t n) noexcept {
    if (!t_tls) return ::read(fd, buf, n);
    const int r = SSL_read(t_tls, buf, static_cast<int>(std::min<size_t>(n, 1 << 30)));
    if (r <= 0) {
        // (Cut off, a timeout, or its goodbye: the same to us. EINTR is tried again by the caller.)
        if (SSL_get_error(t_tls, r) != SSL_ERROR_SYSCALL || errno != EINTR) errno = ECONNRESET;
        ERR_clear_error();
        return r == 0 ? 0 : -1;
    }
    return r;
}

// Read exactly n bytes, looping on EINTR/short reads. Returns false on EOF/error.
static bool read_all(int fd, void* buf, size_t n) noexcept {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        ssize_t r = read_some(fd, p, n);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

// Write exactly n bytes, looping on EINTR/short writes. Returns false on error.
static bool write_all(int fd, const void* buf, size_t n) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    while (n > 0) {
        ssize_t w = 0;
        if (t_tls) {
            w = SSL_write(t_tls, p, static_cast<int>(std::min<size_t>(n, 1 << 30)));
            if (w <= 0 && (SSL_get_error(t_tls, static_cast<int>(w)) != SSL_ERROR_SYSCALL || errno != EINTR)) errno = ECONNRESET;
            if (w <= 0) ERR_clear_error();
        } else {
            w = ::write(fd, p, n);
        }
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return false;
        }
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

static void write_be16(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v >> 8);
    dst[1] = static_cast<uint8_t>(v & 0xFF);
}

// ─── Keysym → Linux scancode mapping ─────────────────────────────────────────

// ASCII 0x20–0x7e → Linux keycode + shift flag
// Returns {keycode, needs_shift}; keycode==-1 means unsupported
struct KeyMapping { int keycode; bool shift; };

static KeyMapping asciiToLinux(uint32_t ks) noexcept {
    // Space
    if (ks == 0x0020) return {57, false};

    // Digits 0-9 (no shift)
    if (ks >= '0' && ks <= '9') {
        // keycodes: 1=ESC, 2='1', 3='2', ..., 11='0'
        return {static_cast<int>((ks == '0') ? 11 : (ks - '0' + 1)), false};
    }

    // Shifted digits: ! @ # $ % ^ & * ( )
    static const struct { char ch; int kc; } shifted_digits[] = {
        {'!',2},{'@',3},{'#',4},{'$',5},{'%',6},{'^',7},{'&',8},{'*',9},{'(',10},{')',11}
    };
    for (auto& e : shifted_digits)
        if (ks == static_cast<uint32_t>(e.ch)) return {e.kc, true};

    // Letters a-z (no shift) / A-Z (shift)
    if (ks >= 'a' && ks <= 'z') {
        // Linux keycodes for a-z:
        // a=30 b=48 c=46 d=32 e=18 f=33 g=34 h=35 i=23 j=36 k=37 l=38
        // m=50 n=49 o=24 p=25 q=16 r=19 s=31 t=20 u=22 v=47 w=17 x=45 y=21 z=44
        static const int kc[] = {
            30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44
        };
        return {kc[ks - 'a'], false};
    }
    if (ks >= 'A' && ks <= 'Z') {
        static const int kc[] = {
            30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44
        };
        return {kc[ks - 'A'], true};
    }

    // Punctuation and symbols
    static const struct { uint32_t sym; int kc; bool sh; } punct[] = {
        {'-',12,false},{'_',12,true},{'=',13,false},{'+',13,true},
        {'[',26,false},{'{',26,true},{']',27,false},{'}',27,true},
        {'\\',43,false},{'|',43,true},{';',39,false},{':',39,true},
        {'\'',40,false},{'"',40,true},{'`',41,false},{'~',41,true},
        {',',51,false},{'<',51,true},{'.',52,false},{'>',52,true},
        {'/',53,false},{'?',53,true},
    };
    for (auto& e : punct)
        if (ks == e.sym) return {e.kc, e.sh};

    return {-1, false};
}

static int keysymToLinux(uint32_t ks) noexcept {
    // ASCII range
    if (ks >= 0x0020 && ks <= 0x007e) {
        return asciiToLinux(ks).keycode;
    }

    switch (ks) {
    case 0xFF08: return 14;  // BackSpace
    case 0xFF09: return 15;  // Tab
    case 0xFF0D: return 28;  // Return
    case 0xFF1B: return 1;   // Escape
    case 0xFF51: return 105; // Left
    case 0xFF52: return 103; // Up
    case 0xFF53: return 106; // Right
    case 0xFF54: return 108; // Down
    case 0xFF50: return 102; // Home
    case 0xFF57: return 107; // End
    case 0xFF55: return 104; // Prior (PgUp)
    case 0xFF56: return 109; // Next (PgDn)
    case 0xFF63: return 110; // Insert
    case 0xFFFF: return 111; // Delete
    case 0xFF7F: return 119; // Pause
    case 0xFFBE: return 59;  // F1
    case 0xFFBF: return 60;  // F2
    case 0xFFC0: return 61;  // F3
    case 0xFFC1: return 62;  // F4
    case 0xFFC2: return 63;  // F5
    case 0xFFC3: return 64;  // F6
    case 0xFFC4: return 65;  // F7
    case 0xFFC5: return 66;  // F8
    case 0xFFC6: return 67;  // F9
    case 0xFFC7: return 68;  // F10
    case 0xFFC8: return 87;  // F11
    case 0xFFC9: return 88;  // F12
    case 0xFFE1: case 0xFFE2: return 42; // Shift_L / Shift_R
    case 0xFFE3: case 0xFFE4: return 29; // Control_L / Control_R
    case 0xFFE7: case 0xFFE8: return 125;// Super_L / Super_R
    case 0xFFE9: case 0xFFEA: return 56; // Alt_L / Alt_R
    case 0xFF20: return 56;  // Meta (treat as Alt)
    case 0xFF8D: return 28;  // KP_Enter
    default: return -1;
    }
}

// ─── Public interface ─────────────────────────────────────────────────────────

void RemoteDesktopService::setCompositor(VulkanCompositor* comp) noexcept {
    comp_ = comp;
}

bool RemoteDesktopService::isRunning() noexcept {
    return running_.load();
}

std::vector<shared::InputMessage> RemoteDesktopService::drainInjectedInput() noexcept {
    std::lock_guard<std::mutex> lock(inject_mutex_);
    std::vector<shared::InputMessage> out;
    out.reserve(inject_queue_.size());
    for (auto& m : inject_queue_) out.push_back(m);
    inject_queue_.clear();
    return out;
}

std::function<std::pair<uint32_t, float>()> RemoteDesktopService::cursor_query_;
std::atomic<uint64_t> RemoteDesktopService::cursor_now_{1 | uint64_t{1000} << 32};

void RemoteDesktopService::setCursorQuery(std::function<std::pair<uint32_t, float>()> query) noexcept {
    cursor_query_ = std::move(query);
}

std::atomic<uint64_t> RemoteDesktopService::drawn_{0};

void RemoteDesktopService::tick(bool drew) noexcept {
    if (drew) ++drawn_;   // (before a picture is taken below: that one has this drawing in it)
    if (cursor_query_ && client_count_.load() != 0) {
        const auto [shape, scale] = cursor_query_();
        cursor_now_.store(shape | static_cast<uint64_t>(std::clamp(scale, 0.5f, 2.0f) * 1000.0f) << 32);
    }
    std::unique_lock<std::mutex> lock(picture_mutex_);
    if (pictures_taken_ == pictures_asked_) return;
    const uint64_t upto = pictures_asked_;
    lock.unlock();
    std::shared_ptr<Picture> got;
    try {
        if (comp_)
            if (auto shot = comp_->captureToShm(0); shot.has_value()) {
                got = std::make_shared<Picture>();
                got->fd.reset(shot->first);
                got->info = shot->second;
            }
    } catch (...) {}
    lock.lock();
    picture_ = std::move(got);
    pictures_taken_ = upto;
    lock.unlock();
    picture_taken_.notify_all();
}

std::shared_ptr<RemoteDesktopService::Picture> RemoteDesktopService::askPicture() noexcept {
    std::unique_lock<std::mutex> lock(picture_mutex_);
    const uint64_t mine = ++pictures_asked_;
    if (!picture_taken_.wait_for(lock, std::chrono::seconds(3), [mine] { return pictures_taken_ >= mine; })) return nullptr;
    return picture_;
}

void RemoteDesktopService::pushInjectedInput(const shared::InputMessage& msg) noexcept {
    std::lock_guard<std::mutex> lock(inject_mutex_);
    // Cap queue at 256 events to avoid memory growth if the event loop stalls
    if (inject_queue_.size() < 256) {
        inject_queue_.push_back(msg);
    }
}

// ─── Server lifecycle ─────────────────────────────────────────────────────────

static void notStarted(int why) {
    svc::tellUser("Network", "Remote desktop didn't start", why == EADDRINUSE ? Words("Another program uses its port (5900). Is another VNC server running?")
                                                                             : Words("{0}", std::strerror(why)));
}

void RemoteDesktopService::startServer() noexcept {
    if (running_.load()) return;

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        const int why = errno;
        std::cerr << "[RemoteDesktop] socket() failed: " << strerror(why) << "\n";
        notStarted(why);
        return;
    }

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(testPort() ? INADDR_LOOPBACK : INADDR_ANY);
    addr.sin_port        = htons(testPort() ? testPort() : kPort);

    if (::bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int why = errno;
        std::cerr << "[RemoteDesktop] bind() failed: " << strerror(why) << "\n";
        notStarted(why);
        ::close(listen_fd_);
        listen_fd_ = -1;
        return;
    }

    if (::listen(listen_fd_, 8) < 0) {
        const int why = errno;
        std::cerr << "[RemoteDesktop] listen() failed: " << strerror(why) << "\n";
        notStarted(why);
        ::close(listen_fd_);
        listen_fd_ = -1;
        return;
    }

    running_.store(true);
    try {
        accept_thread_ = std::thread([]() { acceptLoop(); });
    } catch (const std::system_error& e) {
        std::cerr << "[RemoteDesktop] It couldn't be started: " << e.what() << "\n";
        running_.store(false);
        notStarted(e.code().value());
        ::close(listen_fd_);
        listen_fd_ = -1;
        return;
    }

    std::cout << "[RemoteDesktop] RFB server listening on port " << kPort << "\n";
    broadcastStatus();
}

void RemoteDesktopService::stopServer() noexcept {
    if (!running_.load()) return;

    running_.store(false);

    // shutdown() ends the accept() that waits; close() alone doesn't on FreeBSD: the desktop
    // stood still here until someone connected.
    if (listen_fd_ >= 0) (void)::shutdown(listen_fd_, SHUT_RDWR);
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }

    // And whoever is connected: they'd have gone on until their next key, and with that one.
    // (Each thread takes its own off the count.)
    {
        std::lock_guard<std::mutex> lk(g_clients_mutex);
        for (const int fd : g_clients) (void)::shutdown(fd, SHUT_RDWR);
    }
    std::cout << "[RemoteDesktop] RFB server stopped.\n";
    broadcastStatus();
}

void RemoteDesktopService::acceptLoop() noexcept {
    while (running_.load()) {
        struct sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = ::accept4(listen_fd_,
            reinterpret_cast<struct sockaddr*>(&client_addr), &client_len, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (!running_.load()) break; // server stopped
            if (errno == EINTR) continue;
            std::cerr << "[RemoteDesktop] accept() failed: " << strerror(errno) << "\n";
            std::this_thread::sleep_for(std::chrono::seconds(1));   // (out of descriptors, say: not over and over)
            continue;
        }
        const int to_end_it = ::fcntl(client_fd, F_DUPFD_CLOEXEC, 0);
        if (to_end_it < 0) {
            ::close(client_fd);
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_clients_mutex);
            g_clients.insert(to_end_it);
        }

        ++client_count_;
        std::cout << "[RemoteDesktop] VNC client connected (total: "
                  << client_count_.load() << ")\n";
        broadcastStatus();

        // Detach a thread per client
        aside([client_fd, to_end_it]() {
            try { clientLoop(client_fd); } catch (...) { ::close(client_fd); }
            std::lock_guard<std::mutex> lk(g_clients_mutex);
            g_clients.erase(to_end_it);
            ::close(to_end_it);
        });
    }
}

// ─── RFB client handshake + message loop ──────────────────────────────────────

void RemoteDesktopService::clientLoop(int fd) noexcept {
    const TlsEnd tls_end;
    // Ten seconds to say something, until the password is right: it's anyone on the network till then.
    const timeval soon{10, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &soon, sizeof(soon));
    // 1. Version handshake
    if (!write_all(fd, "RFB 003.008\n", 12)) { ::close(fd); --client_count_; broadcastStatus(); return; }

    char ver[12]{};
    if (!read_all(fd, ver, 12)) { ::close(fd); --client_count_; broadcastStatus(); return; }

    // 2. Security. Never security type None: this socket gives full keyboard
    // and mouse control of the desktop to anyone on the network.
    const std::string password = currentPassword();
    if (password.empty()) {
        // RFB 3.8: zero security types + a reason, then close.
        static constexpr char kReason[] = "Remote desktop needs a password (Settings)";
        uint8_t none[5] = {0, 0, 0, 0, static_cast<uint8_t>(sizeof(kReason) - 1)};
        write_all(fd, none, 5);
        write_all(fd, kReason, sizeof(kReason) - 1);
        ::close(fd); --client_count_; broadcastStatus(); return;
    } else {
        // The password is asked for either way (VNC Auth); a viewer that can, has the
        // connection encrypted first (VeNCrypt), and that's offered first.
        // With "Require encryption" on, that's the one way in.
        SSL_CTX* const tls = tlsContext();
        const bool only = encryptedOnly().load();
        if (only && !tls) {
            static constexpr char kWhy[] = "Remote desktop requires encryption, and has no certificate";
            const uint8_t none[5] = {0, 0, 0, 0, static_cast<uint8_t>(sizeof(kWhy) - 1)};
            write_all(fd, none, 5);
            write_all(fd, kWhy, sizeof(kWhy) - 1);
            ::close(fd); --client_count_; broadcastStatus(); return;
        }
        const uint8_t sec[3] = {static_cast<uint8_t>(tls && !only ? 2 : 1), tls ? rfb::kVeNCrypt : uint8_t{2}, 2};
        if (!write_all(fd, sec, sec[0] + 1u)) { ::close(fd); --client_count_; broadcastStatus(); return; }

        uint8_t picked = 0;
        if (!read_all(fd, &picked, 1)) { ::close(fd); --client_count_; broadcastStatus(); return; }
        if (only && picked != rfb::kVeNCrypt) {
            std::cerr << "[RemoteDesktop] A viewer that doesn't encrypt was refused\n";
            ::close(fd); --client_count_; broadcastStatus(); return;
        }
        if (picked == rfb::kVeNCrypt && tls) {
            // Its version (0.2, the one there is), the one way of it we speak (X509Vnc),
            // a byte that says go on, and then both sides are in TLS.
            uint8_t theirs[2]{}, way[4]{};
            const uint8_t ours[2] = {0, 2}, ways[5] = {1, 0, 0, static_cast<uint8_t>(rfb::kX509Vnc >> 8), static_cast<uint8_t>(rfb::kX509Vnc)};
            bool on = write_all(fd, ours, 2) && read_all(fd, theirs, 2);
            if (on && !(theirs[0] == 0 && theirs[1] == 2)) {
                const uint8_t no = 1;
                write_all(fd, &no, 1);
                on = false;
            }
            const uint8_t yes = 0, go = 1;
            on = on && write_all(fd, &yes, 1) && write_all(fd, ways, 5) && read_all(fd, way, 4) &&
                 (static_cast<uint32_t>(way[0]) << 24 | static_cast<uint32_t>(way[1]) << 16 | static_cast<uint32_t>(way[2]) << 8 | way[3]) == rfb::kX509Vnc &&
                 write_all(fd, &go, 1);
            SSL* ssl = on ? SSL_new(tls) : nullptr;
            if (ssl && SSL_set_fd(ssl, fd) == 1 && SSL_accept(ssl) == 1) {
                t_tls = ssl;
            } else {
                if (ssl) SSL_free(ssl);
                ERR_clear_error();
                std::cerr << "[RemoteDesktop] A viewer's encrypted sign-in didn't come about, closing it\n";
                ::close(fd); --client_count_; broadcastStatus(); return;
            }
        } else if (picked != 2) {
            ::close(fd); --client_count_; broadcastStatus(); return;
        }

        if (!doVncAuth(fd, password)) {
            std::cerr << "[RemoteDesktop] VNC auth failed — closing\n";
            std::this_thread::sleep_for(std::chrono::seconds(1));   // slow down guessing
            // SecurityResult: fail
            uint8_t fail[4] = {0, 0, 0, 1};
            write_all(fd, fail, 4);
            ::close(fd);
            --client_count_;
            broadcastStatus();
            return;
        }

        uint8_t ok[4] = {0, 0, 0, 0};
        if (!write_all(fd, ok, 4)) { ::close(fd); --client_count_; broadcastStatus(); return; }
    }

    // 3. ClientInit
    uint8_t client_init = 0;
    if (!read_all(fd, &client_init, 1)) { ::close(fd); --client_count_; broadcastStatus(); return; }

    const timeval whenever{0, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &whenever, sizeof(whenever));

    // The screen's own size: what it's told now is what it can be sent.
    uint32_t w = 0, h = 0;
    if (const auto first = askPicture()) {
        w = first->info.width_;
        h = first->info.height_;
        testSize(w, h);
    }
    if (w == 0 || h == 0 || w > 0xffff || h > 0xffff) { ::close(fd); --client_count_; broadcastStatus(); return; }

    // 4. ServerInit
    // Pixel format: 32 bpp, 24 depth, little-endian, true-colour
    // R-shift=16, G-shift=8, B-shift=0 (XRGB / BGRA byte order)
    const char* name = "FreeBSD-X";
    uint32_t name_len = htonl(static_cast<uint32_t>(std::strlen(name)));

    // Build ServerInit on the stack
    uint8_t sinit[24 + 9]; // header + name (9 bytes)
    uint16_t be_w = htons(static_cast<uint16_t>(w));
    uint16_t be_h = htons(static_cast<uint16_t>(h));
    std::memcpy(sinit + 0, &be_w, 2);
    std::memcpy(sinit + 2, &be_h, 2);
    // Pixel format (16 bytes at offset 4):
    sinit[4]  = 32;  // bits-per-pixel
    sinit[5]  = 24;  // depth
    sinit[6]  = 0;   // big-endian flag
    sinit[7]  = 1;   // true-colour flag
    uint16_t max255 = htons(255);
    std::memcpy(sinit + 8,  &max255, 2); // red-max
    std::memcpy(sinit + 10, &max255, 2); // green-max
    std::memcpy(sinit + 12, &max255, 2); // blue-max
    sinit[14] = 16; // red-shift
    sinit[15] = 8;  // green-shift
    sinit[16] = 0;  // blue-shift
    sinit[17] = 0; sinit[18] = 0; sinit[19] = 0; // 3 padding bytes
    std::memcpy(sinit + 20, &name_len, 4);
    std::memcpy(sinit + 24, name, 9);

    if (!write_all(fd, sinit, sizeof(sinit))) { ::close(fd); --client_count_; broadcastStatus(); return; }

    // 5. Message loop. A picture that was asked for and has nothing new in it yet waits here,
    // looked at again every 50 ms, and what the visitor types and points at is read meanwhile.
    Visitor v;
    v.w = w;
    v.h = h;
    v.clip_seen = ClipboardService::changes();   // (what was copied before it came isn't sent it unasked)
    // A cut-text message to the viewer: the protocol's own, or (flags) the Extended Clipboard's.
    const auto cut = [fd](std::string_view text) {
        std::vector<uint8_t> m = {3, 0, 0, 0, static_cast<uint8_t>(text.size() >> 24), static_cast<uint8_t>(text.size() >> 16),
                                  static_cast<uint8_t>(text.size() >> 8), static_cast<uint8_t>(text.size())};
        m.insert(m.end(), text.begin(), text.end());
        return write_all(fd, m.data(), m.size());
    };
    const auto extended = [fd](uint32_t flags, const std::vector<uint8_t>& more) {
        const auto length = static_cast<uint32_t>(-static_cast<int32_t>(4 + more.size()));
        std::vector<uint8_t> m = {3, 0, 0, 0, static_cast<uint8_t>(length >> 24), static_cast<uint8_t>(length >> 16), static_cast<uint8_t>(length >> 8),
                                  static_cast<uint8_t>(length), static_cast<uint8_t>(flags >> 24), static_cast<uint8_t>(flags >> 16),
                                  static_cast<uint8_t>(flags >> 8), static_cast<uint8_t>(flags)};
        m.insert(m.end(), more.begin(), more.end());
        return write_all(fd, m.data(), m.size());
    };
    // Text the visitor copied, on the desktop's clipboard (and not sent back to it).
    const auto copied = [&v](std::string text) {
        v.clip_own = text;
        ClipboardHistoryService::record(text);
        ClipboardService::set(std::move(text));
    };
    uint8_t type = 0;
    while (running_.load()) {
        // Something was copied on the desktop: the viewer is told there's text to ask for,
        // or, one that knows only the protocol's own cut text, is sent it.
        if (const uint64_t changes = ClipboardService::changes(); changes != v.clip_seen) {
            v.clip_seen = changes;
            const std::string text = ClipboardService::text();
            if (text != v.clip_own) {
                v.clip_own.clear();
                if (v.clip_extended ? !extended(rfb::kClipNotify | (text.empty() ? 0 : rfb::kClipText), {}) : !text.empty() && !cut(rfb::toLatin1(text))) goto done;
            }
        }
        struct pollfd waiting{fd, POLLIN, 0};
        // (What TLS has already read and unpacked is there without the socket saying so.)
        const int ready = t_tls && SSL_pending(t_tls) > 0 ? 1 : ::poll(&waiting, 1, v.wanted ? 50 : 250);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!running_.load()) break;   // (turned off meanwhile: this one isn't done)
        if (ready == 0) {
            if (v.wanted && !sendFrameUpdate(fd, v)) goto done;
            continue;
        }
        ssize_t r = read_some(fd, &type, 1);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }

        switch (type) {
        case 0: { // SetPixelFormat: every viewer says how it wants its pixels
            uint8_t spf[19]{};
            if (!read_all(fd, spf, 19)) goto done;   // 3 pad + the format
            const auto asked = rfb::PixelFormat::parse(spf + 3);
            if (!asked) {
                std::cerr << "[RemoteDesktop] A viewer asked for pixels that can't be sent (a colour map, or "
                          << static_cast<int>(spf[3]) << " bits), closing it\n";
                goto done;
            }
            v.format = *asked;
            v.cursor_sent = ~uint64_t{0};            // (the pointer again, in these pixels)
            break;
        }
        case 2: { // SetEncodings: what it can unpack, the one it likes best first
            uint8_t se[3]{};
            if (!read_all(fd, se, 3)) goto done;     // 1 pad + how many
            const size_t count = static_cast<size_t>(se[1]) << 8 | se[2];
            std::vector<uint8_t> list(count * 4);
            if (count != 0 && !read_all(fd, list.data(), list.size())) goto done;
            v.zrle = false;
            v.cursor = false;
            v.resizes = false;
            v.clip_extended = false;
            v.cursor_sent = ~uint64_t{0};
            for (size_t i = 0; i < count; ++i) {
                const auto coding = static_cast<int32_t>(static_cast<uint32_t>(list[i * 4]) << 24 | static_cast<uint32_t>(list[i * 4 + 1]) << 16 |
                                                         static_cast<uint32_t>(list[i * 4 + 2]) << 8 | list[i * 4 + 3]);
                if (coding == rfb::kZrle) v.zrle = true;
                if (coding == rfb::kCursor) v.cursor = true;
                if (coding == rfb::kDesktopSize) v.resizes = true;
                if (coding == rfb::kExtendedClipboard) v.clip_extended = true;
            }
            // What we take of the Extended Clipboard, said each time it's listed: text, and
            // no more than kClipMost of it unasked.
            if (v.clip_extended) {
                const uint32_t most = static_cast<uint32_t>(rfb::kClipMost);
                if (!extended(rfb::kClipCaps | rfb::kClipText | rfb::kClipRequest | rfb::kClipPeek | rfb::kClipNotify | rfb::kClipProvide,
                              {static_cast<uint8_t>(most >> 24), static_cast<uint8_t>(most >> 16), static_cast<uint8_t>(most >> 8), static_cast<uint8_t>(most)}))
                    goto done;
            }
            break;
        }
        case 3: { // FramebufferUpdateRequest
            uint8_t fbur[9]{};
            if (!read_all(fd, fbur, 9)) goto done;
            if (fbur[0] == 0) v.whole = true;        // not incremental: all of it, changed or not
            v.wanted = true;
            if (!sendFrameUpdate(fd, v)) goto done;
            break;
        }
        case 4: { // KeyEvent
            uint8_t kev[7]{};
            if (!read_all(fd, kev, 7)) goto done;
            {
                uint8_t down = kev[0];
                uint32_t keysym = (static_cast<uint32_t>(kev[3]) << 24) |
                                  (static_cast<uint32_t>(kev[4]) << 16) |
                                  (static_cast<uint32_t>(kev[5]) << 8)  |
                                   static_cast<uint32_t>(kev[6]);
                injectKeyEvent(keysym, down);
            }
            break;
        }
        case 5: { // PointerEvent
            uint8_t pev[5]{};
            if (!read_all(fd, pev, 5)) goto done;
            {
                uint8_t btn    = pev[0];
                uint16_t px    = (static_cast<uint16_t>(pev[1]) << 8) | pev[2];
                uint16_t py    = (static_cast<uint16_t>(pev[3]) << 8) | pev[4];
                injectPointerEvent(btn, px, py);
            }
            break;
        }
        case 6: { // ClientCutText: what the visitor copied
            uint8_t cct[7]{};
            if (!read_all(fd, cct, 7)) goto done; // 3 pad + 4 len
            const auto length = static_cast<int32_t>(static_cast<uint32_t>(cct[3]) << 24 | static_cast<uint32_t>(cct[4]) << 16 |
                                                     static_cast<uint32_t>(cct[5]) << 8 | cct[6]);
            // (INT32_MIN has no positive; and more than is taken: it's put out, as what
            // follows can't be told from the next message without reading it all.)
            const size_t size = length == INT32_MIN ? SIZE_MAX : static_cast<size_t>(length < 0 ? -length : length);
            if (size > rfb::kClipMost + 64) {
                std::cerr << "[RemoteDesktop] A viewer sent more copied text than is taken, closing it\n";
                goto done;
            }
            std::vector<uint8_t> body(size);
            if (size != 0 && !read_all(fd, body.data(), size)) goto done;
            if (length >= 0) {                                    // the protocol's own: ISO 8859-1
                copied(rfb::fromLatin1({reinterpret_cast<const char*>(body.data()), size}));
                break;
            }
            // The Extended Clipboard: flags, then what the action has with it.
            if (size < 4 || !v.clip_extended) goto done;
            const uint32_t flags = static_cast<uint32_t>(body[0]) << 24 | static_cast<uint32_t>(body[1]) << 16 | static_cast<uint32_t>(body[2]) << 8 | body[3];
            if (flags & rfb::kClipCaps) break;                    // (what it takes: we only ever tell it there's text)
            if (flags & rfb::kClipNotify) {                       // it has copied something: text is asked for
                if ((flags & rfb::kClipText) && !extended(rfb::kClipRequest | rfb::kClipText, {})) goto done;
            } else if (flags & rfb::kClipProvide) {               // ... and here it is
                if (auto text = rfb::unpackText(flags, body.data() + 4, size - 4)) copied(std::move(*text));
            } else if (flags & rfb::kClipPeek) {                  // is there anything?
                if (!extended(rfb::kClipNotify | (ClipboardService::text().empty() ? 0 : rfb::kClipText), {})) goto done;
            } else if (flags & rfb::kClipRequest) {               // it pastes: the desktop's text
                if (flags & rfb::kClipText) {
                    const std::vector<uint8_t> packed = rfb::packText(ClipboardService::text());
                    if (!packed.empty() && !extended(rfb::kClipProvide | rfb::kClipText, packed)) goto done;
                }
            }
            break;
        }
        default:
            // Unknown message type — can't recover without knowing length
            // Log and close
            std::cerr << "[RemoteDesktop] Unknown RFB message type " << (int)type << ", closing client\n";
            goto done;
        }
    }

done:
    ::close(fd);
    if (client_count_.load() > 0) --client_count_;
    std::cout << "[RemoteDesktop] VNC client disconnected (remaining: "
              << client_count_.load() << ")\n";
    broadcastStatus();
}

// ─── VNC Auth ─────────────────────────────────────────────────────────────────

bool RemoteDesktopService::doVncAuth(int fd, const std::string& password) noexcept {
    // Generate 16-byte random challenge
    uint8_t challenge[16]{};
    arc4random_buf(challenge, 16);
    if (!write_all(fd, challenge, 16)) return false;

    // Read 16-byte response from client
    uint8_t response[16]{};
    if (!read_all(fd, response, 16)) return false;

    // The response must be the challenge DES-encrypted with the password.
    return vnc::verify(password, challenge, response);
}

// Whether a viewer that doesn't encrypt is refused: kept across restarts.
static std::atomic<bool>& encryptedOnly() noexcept {
    static std::atomic<bool> only = [] {
        uint32_t kept[1] = {0};
        try { toggle::loadInts("remote-desktop-encrypted", kept, 1); } catch (...) {}
        return kept[0] != 0;
    }();
    return only;
}
static std::string g_tls_fingerprint;   // (written once, in tlsContext(), before it first returns)

// The password, kept for the next start in a file its owner alone reads. As it is, and not
// a sum of it: the sign-in's answer is worked out from the password itself (VNC Auth), so
// the desktop has to have it. Empty: there's none, and no file.
static void keepPassword(const std::string& password) noexcept {
    try {
        const std::string path = fbx::shared::appdata::desktop("remote-desktop-password"), tmp = path + ".new";
        (void)::unlink(tmp.c_str());
        if (password.empty()) {
            (void)::unlink(path.c_str());
            return;
        }
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return;
        const bool written = ::write(fd, password.data(), password.size()) == static_cast<ssize_t>(password.size());
        ::close(fd);
        if (!written || ::rename(tmp.c_str(), path.c_str()) != 0) (void)::unlink(tmp.c_str());
    } catch (...) {}
}

// Whether it was left on.
static void keepOn(bool on) noexcept {
    const uint32_t kept[1] = {on ? 1u : 0u};
    try { toggle::saveInts("remote-desktop-on", kept, 1); } catch (...) {}
}

void RemoteDesktopService::restore() noexcept {
    try {
        std::string kept;
        {
            std::ifstream f(fbx::shared::appdata::desktop("remote-desktop-password"), std::ios::binary);
            char buf[129]{};
            f.read(buf, 128);
            kept.assign(buf, static_cast<size_t>(f.gcount()));
            OPENSSL_cleanse(buf, sizeof(buf));
        }
        if (kept.empty()) return;
        {
            std::lock_guard<std::mutex> lk(password_mutex_);
            password_ = kept;
        }
        OPENSSL_cleanse(kept.data(), kept.size());
        uint32_t on[1] = {0};
        toggle::loadInts("remote-desktop-on", on, 1);
        if (on[0] != 0) {
            std::cout << "[RemoteDesktop] On again, as it was left\n";
            startServer();
        }
    } catch (...) {}
}

shared::RemoteDesktopStatus RemoteDesktopService::status() noexcept {
    shared::RemoteDesktopStatus st{};
    st.running_        = running_.load() ? 1u : 0u;
    st.port_           = kPort;
    st.client_count_   = st.running_ ? client_count_.load() : 0u;
    st.password_set_   = currentPassword().empty() ? 0u : 1u;
    st.encrypted_only_ = encryptedOnly().load() ? 1u : 0u;
    // (The certificate is made when Remote Desktop is first on: none is, for one who never uses it.)
    if (st.running_ && tlsContext()) std::strncpy(st.fingerprint_, g_tls_fingerprint.c_str(), sizeof(st.fingerprint_) - 1);
    return st;
}

// The certificate, read or made the first time a visitor comes or Settings asks. Null: there's none, and
// sign-in is unencrypted as it was.
ssl_ctx_st* RemoteDesktopService::tlsContext() noexcept {
    static std::once_flag once;
    static SSL_CTX* ctx = nullptr;
    try {
        std::call_once(once, [] {
            std::string fingerprint;
            ctx = rfb::serverContext(fbx::shared::appdata::desktop("remote-desktop.pem"), fingerprint);
            if (ctx) g_tls_fingerprint = fingerprint;
            if (ctx) std::cout << "[RemoteDesktop] Encrypted sign-in, certificate SHA-256 " << fingerprint << "\n" << std::flush;
            else std::cerr << "[RemoteDesktop] No certificate could be made: sign-in is unencrypted\n";
        });
    } catch (...) {}
    return ctx;
}

std::string RemoteDesktopService::currentPassword() noexcept {
    std::lock_guard<std::mutex> lk(password_mutex_);
    return password_;
}

// ─── Frame capture and send ───────────────────────────────────────────────────

// The picture `v` asked for, if there is one to send: all of it, or what changed since the
// last it was sent. Nothing new: nothing is sent and it stays wanted. False: the visitor's gone.
bool RemoteDesktopService::sendFrameUpdate(int fd, Visitor& v) noexcept {
    // The screen hasn't been drawn since the picture this visitor has: there's nothing new
    // to look for, and no picture is taken. (A picture is all of the screen copied out, and
    // was taken twenty times a second for as long as a viewer sat before a still screen.)
    // A drawing between this count and the picture is in the picture, and looked for again.
    const uint64_t drawn = drawn_.load();
    const uint64_t pointer_now = cursor_now_.load();
    if (!v.whole && !v.last.empty() && drawn == v.drawn_seen && !(v.cursor && pointer_now != v.cursor_sent)) return true;
    v.drawn_seen = drawn;
    const auto shot = askPicture();
    void* at = MAP_FAILED;
    size_t bytes = 0;
    if (shot) {
        bytes = static_cast<size_t>(shot->info.stride_) * shot->info.height_;
        at = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, shot->fd.get(), 0);
    }
    if (at == MAP_FAILED) return true;                  // (none in time: looked for again)
    // Another resolution since it was told (another monitor plugged in). A viewer that can
    // be told is, in an update of that alone, and asks for the picture again; another gets
    // as much of the screen as there's room for in the size it has.
    uint32_t w = shot->info.width_, h = shot->info.height_;
    testSize(w, h);
    if (w != v.w || h != v.h) {
        if (v.resizes && w <= 0xffff && h <= 0xffff) {
            ::munmap(at, bytes);
            uint8_t told[16] = {0, 0, 0, 1};
            write_be16(told + 8, static_cast<uint16_t>(w));
            write_be16(told + 10, static_cast<uint16_t>(h));
            const auto coding = static_cast<uint32_t>(rfb::kDesktopSize);
            told[12] = static_cast<uint8_t>(coding >> 24);
            told[13] = static_cast<uint8_t>(coding >> 16);
            told[14] = static_cast<uint8_t>(coding >> 8);
            told[15] = static_cast<uint8_t>(coding);
            v.w = w;
            v.h = h;
            v.last.clear();
            v.whole = true;        // (all of it next, whatever it asks for)
            v.wanted = false;
            return write_all(fd, told, sizeof(told));
        }
        w = std::min(w, v.w);
        h = std::min(h, v.h);
    }
    bool sent = true;
    try {
        // Our own copy, a row right after another: the next is compared with it.
        std::vector<uint8_t> now(static_cast<size_t>(w) * h * 4);
        const auto* pixels = static_cast<const uint8_t*>(at);
        for (uint32_t row = 0; row < h; ++row)
            std::memcpy(now.data() + static_cast<size_t>(row) * w * 4, pixels + static_cast<size_t>(row) * shot->info.stride_, static_cast<size_t>(w) * 4);
        ::munmap(at, bytes);
        at = MAP_FAILED;

        std::vector<rfb::Rect> rects;
        if (v.whole || v.last.size() != now.size()) rects.push_back({0, 0, static_cast<uint16_t>(w), static_cast<uint16_t>(h)});
        else rects = rfb::changed(now.data(), v.last.data(), w, h, w * 4);
        // The pointer's shape, when it's another than the viewer has: a rectangle of its own.
        const uint64_t pointer = cursor_now_.load();
        constexpr uint32_t kSide = 64;
        bool shape_new = v.cursor && pointer != v.cursor_sent;
        std::vector<uint32_t> drawn;
        int32_t hot_x = 0, hot_y = 0;
        if (shape_new) {
            drawn.assign(kSide * kSide, 0);
            DrawCursorShape(static_cast<uint32_t>(pointer), static_cast<float>(pointer >> 32) / 1000.0f, drawn.data(), kSide, kSide, hot_x, hot_y);
            hot_x = std::clamp(hot_x, 0, 63);
            hot_y = std::clamp(hot_y, 0, 63);
            std::vector<uint32_t> picture = drawn;
            picture.push_back(static_cast<uint32_t>(hot_y * 64 + hot_x));
            // (~0: it has none yet, or none in the pixels it wants now.)
            shape_new = v.cursor_sent == ~uint64_t{0} || picture != v.cursor_picture;
            v.cursor_picture = std::move(picture);
            v.cursor_sent = pointer;
        }
        if (rects.empty() && !shape_new) return true;

        const size_t count = rects.size() + (shape_new ? 1 : 0);
        std::vector<uint8_t> out = {0, 0, static_cast<uint8_t>(count >> 8), static_cast<uint8_t>(count)};
        if (shape_new) {
            uint8_t head[12]{};
            write_be16(head, static_cast<uint16_t>(hot_x));   // (where it points, in it)
            write_be16(head + 2, static_cast<uint16_t>(hot_y));
            write_be16(head + 4, kSide);
            write_be16(head + 6, kSide);
            const auto coding = static_cast<uint32_t>(rfb::kCursor);
            head[8] = static_cast<uint8_t>(coding >> 24);
            head[9] = static_cast<uint8_t>(coding >> 16);
            head[10] = static_cast<uint8_t>(coding >> 8);
            head[11] = static_cast<uint8_t>(coding);
            out.insert(out.end(), head, head + sizeof(head));
            rfb::cursor(v.format, drawn.data(), kSide, kSide, kSide, out);
        }
        for (const rfb::Rect& r : rects) {
            uint8_t head[12]{};
            write_be16(head, r.x);
            write_be16(head + 2, r.y);
            write_be16(head + 4, r.w);
            write_be16(head + 6, r.h);
            const size_t head_at = out.size();
            out.insert(out.end(), head, head + sizeof(head));
            // Packed for a viewer that takes it; as they are otherwise (and if packing fails).
            if (v.zrle && v.packer.encode(v.format, now.data(), w * 4, r, out)) out[head_at + 11] = static_cast<uint8_t>(rfb::kZrle);
            else rfb::raw(v.format, now.data(), w * 4, r, out);
        }
        sent = write_all(fd, out.data(), out.size());
        v.last = std::move(now);
        v.whole = false;
        v.wanted = false;
    } catch (...) {
        sent = false;                                   // (out of memory: this visitor goes)
    }
    if (at != MAP_FAILED) ::munmap(at, bytes);
    return sent;
}

// ─── Input injection ──────────────────────────────────────────────────────────

void RemoteDesktopService::injectKeyEvent(uint32_t keysym, uint8_t down) noexcept {
    int linux_kc = keysymToLinux(keysym);
    if (linux_kc < 0) return;

    shared::InputMessage msg{};
    msg.type_    = shared::InputEventType::KeyPress;
    msg.value_a_ = linux_kc;
    msg.value_b_ = down ? 1 : 0;
    msg.modifiers_ = 0;

    // For ASCII printable, also set char_value_ so text inputs work
    if (keysym >= 0x0020 && keysym <= 0x007e && down) {
        msg.char_value_ = static_cast<int32_t>(keysym);
    }

    pushInjectedInput(msg);
}

void RemoteDesktopService::injectPointerEvent(uint8_t btn, uint16_t x, uint16_t y) noexcept {
    // Thread-local tracking of previous state for delta computation
    static uint16_t last_x   = 0;
    static uint16_t last_y   = 0;
    static uint8_t  last_btn = 0;

    if (x != last_x || y != last_y) {
        shared::InputMessage msg{};
        msg.type_    = shared::InputEventType::MouseMove;
        msg.value_a_ = static_cast<int32_t>(x) - static_cast<int32_t>(last_x);
        msg.value_b_ = static_cast<int32_t>(y) - static_cast<int32_t>(last_y);
        pushInjectedInput(msg);
        last_x = x;
        last_y = y;
    }

    if (btn != last_btn) {
        // RFB button mask: bit0=left, bit1=middle, bit2=right,
        //                  bit3=scroll-up, bit4=scroll-down
        auto button_changed = [&](uint8_t bit, int btn_code) {
            bool now = (btn      & bit) != 0;
            bool was = (last_btn & bit) != 0;
            if (now != was) {
                shared::InputMessage msg{};
                msg.type_    = shared::InputEventType::MouseButton;
                msg.value_a_ = btn_code;
                msg.value_b_ = now ? 1 : 0;
                pushInjectedInput(msg);
            }
        };

        button_changed(0x01, 272); // BTN_LEFT
        button_changed(0x02, 274); // BTN_MIDDLE
        button_changed(0x04, 273); // BTN_RIGHT

        // Scroll wheel (bit 3 = up, bit 4 = down)
        if ((btn & 0x08) && !(last_btn & 0x08)) {
            shared::InputMessage msg{};
            msg.type_    = shared::InputEventType::MouseWheel;
            msg.value_b_ = -shared::kWheelNotch; // a notch up
            pushInjectedInput(msg);
        }
        if ((btn & 0x10) && !(last_btn & 0x10)) {
            shared::InputMessage msg{};
            msg.type_    = shared::InputEventType::MouseWheel;
            msg.value_b_ = shared::kWheelNotch;  // a notch down
            pushInjectedInput(msg);
        }

        last_btn = btn;
    }
}

// ─── XBus message handler ─────────────────────────────────────────────────────

bool RemoteDesktopService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                          const shared::XBusMessage& msg) noexcept {
    using Op = shared::RemoteDesktopOpcode;

    shared::XBusMessage response = msg;

    switch (static_cast<Op>(msg.opcode_)) {
    case Op::GetStatus: {
        const shared::RemoteDesktopStatus st = status();
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }
    case Op::Enable: {
        // No password, no server: it would hand the desktop to anyone.
        if (currentPassword().empty())
            std::cerr << "[RemoteDesktop] Not starting: set a password first\n";
        else
            startServer();
        keepOn(running_.load());
        // Ack: send current status
        const shared::RemoteDesktopStatus st = status();
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }
    case Op::Disable: {
        stopServer();
        keepOn(false);
        const shared::RemoteDesktopStatus st = status();
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }
    case Op::SetPassword: {
        shared::RemoteDesktopPasswordRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.password_[sizeof(req.password_) - 1] = '\0';
        bool cleared;
        {
            std::lock_guard<std::mutex> lk(password_mutex_);
            password_ = std::string(req.password_, strnlen(req.password_, sizeof(req.password_)));
            cleared = password_.empty();
            keepPassword(password_);
        }
        OPENSSL_cleanse(req.password_, sizeof(req.password_));
        std::cout << "[RemoteDesktop] Password " << (cleared ? "cleared" : "set") << "\n";
        if (cleared && running_.load()) stopServer();   // no password → no server
        if (cleared) keepOn(false);
        // Ack
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }
    case Op::SetEncrypted: {
        uint32_t on = 0;
        std::memcpy(&on, msg.payload_, sizeof(on));
        const bool was = encryptedOnly().exchange(on != 0);
        const uint32_t kept[1] = {on != 0 ? 1u : 0u};
        try { toggle::saveInts("remote-desktop-encrypted", kept, 1); } catch (...) {}
        std::cout << "[RemoteDesktop] Encryption " << (on ? "required" : "not required") << "\n";
        // Turned on: those connected now may not be encrypted, so all are put out and
        // come again (as when it's turned off and on).
        if (on && !was && running_.load()) {
            stopServer();
            startServer();
        }
        const shared::RemoteDesktopStatus st = status();
        std::memcpy(response.payload_, &st, sizeof(st));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        broadcastStatus();
        break;
    }
    default:
        return false;
    }

    return true;
}

// ─── Broadcast helpers ────────────────────────────────────────────────────────

void RemoteDesktopService::broadcastStatus() noexcept {
    shared::XBusMessage msg{};
    msg.magic_ = shared::XBUS_MAGIC;
    std::strncpy(msg.service_name_, "com.freebsdx.RemoteDesktop",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(shared::RemoteDesktopOpcode::StatusChanged);

    const shared::RemoteDesktopStatus st = status();
    std::memcpy(msg.payload_, &st, sizeof(st));

    BroadcastXBusMessage(msg);
}

} // namespace fbx::xserver
