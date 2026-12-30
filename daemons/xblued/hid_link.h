#pragma once

// One connected keyboard or mouse: a process of its own (xblued started again as "xblued
// --input"), so that what the device sends is never read by the root daemon with everybody's
// link keys in its memory. It opens /dev/uinput while it's root, becomes nobody, makes the
// connection, and goes into capability mode before it reads the first report: from then on it
// can only move what comes from this device to its own two input devices.
//
// Its descriptors: 3 xblued (its name and what's kept of it in; what it says it is out),
// 4 and 5 the control and interrupt channels, if the device connected to us.

#include "xserver/hci.h"
#include "xserver/hid_events.h"
#include "xserver/hid_sdp.h"

#define L2CAP_SOCKET_CHECKED
#include <bluetooth.h>
#include <sdp.h>

#include <sys/capsicum.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

#include <dev/evdev/input.h>
#include <dev/evdev/uinput.h>

namespace fbx::xserver::xblued {

inline constexpr uint16_t kHidControl = 0x11, kHidInterrupt = 0x13;   // L2CAP PSMs
inline constexpr int kLinkChannel = 3, kLinkControl = 4, kLinkInterrupt = 5;
inline constexpr size_t kLinkName = 64;                               // xblued's first message: the name, then the descriptor

// (Tests: sockets in a folder stand in for the radio and for /dev/uinput.)
inline int fakeSocket(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof(a.sun_path)) return -1;
    std::memcpy(a.sun_path, path.c_str(), path.size());
    const int s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s >= 0 && ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { ::close(s); return -1; }
    return s;
}

class HidLink {
public:
    HidLink(const hci::BdAddr& a, bool came, std::string fake) : addr_(a), came_(came), fake_(std::move(fake)),
        real_input_(fake_.empty() || ::access((fake_ + "/uinput-keyboard").c_str(), F_OK) != 0) {}

    int run() {
        ::signal(SIGPIPE, SIG_IGN);
        ::alarm(60);                                  // (for all until the first report is waited for)
        uint8_t first[kLinkName + hid::Reader::kMaxDescriptor];
        const ssize_t n = ::recv(kLinkChannel, first, sizeof(first), 0);
        if (n < static_cast<ssize_t>(kLinkName)) return 1;
        name_.assign(reinterpret_cast<const char*>(first), ::strnlen(reinterpret_cast<const char*>(first), kLinkName - 1));
        std::vector<uint8_t> descriptor(first + kLinkName, first + n);

        keyboard_ = openInput("keyboard");
        mouse_ = openInput("mouse");
        if (keyboard_ < 0 || mouse_ < 0) return said("can't open /dev/uinput");
        if (::geteuid() == 0 && (::setgroups(0, nullptr) != 0 || ::setgid(kNobody) != 0 || ::setuid(kNobody) != 0)) return said("can't stop being root");

        const bool known = !descriptor.empty();
        std::vector<uint8_t> is;                      // whether it waits to be called, then its descriptor
        if (!known && (is = askWhatItIs()).size() > 1) descriptor.assign(is.begin() + 1, is.end());
        if (came_) {
            control_ = kLinkControl;
            interrupt_ = kLinkInterrupt;
        } else if ((control_ = channel(kHidControl)) < 0 || (interrupt_ = channel(kHidInterrupt)) < 0) {
            return said("no connection");
        }
        if (::cap_enter() != 0 && errno != ENOSYS) return said("no capability mode");

        hid::Reader reader(descriptor);
        if (!reader.keyboard() && !reader.mouse()) { errno = 0; return said("it isn't a keyboard or a mouse we can read"); }
        if (!known) (void)::send(kLinkChannel, is.data(), is.size(), MSG_EOR);
        if ((reader.keyboard() && !makeKeyboard(reader)) || (reader.mouse() && !makeMouse(reader))) return said("no input device");
        std::fprintf(stderr, "xblued: %s (%s): %s\n", addr_.str().c_str(), name_.c_str(),
                     reader.keyboard() && reader.mouse() ? "a keyboard and mouse" : reader.keyboard() ? "a keyboard" : "a mouse");
        ::alarm(0);
        pass(reader);
        write(reader.letGo());
        return 0;
    }

private:
    static constexpr uid_t kNobody = 65534;

    int said(const char* what) const {
        std::fprintf(stderr, "xblued: %s (%s): %s%s%s\n", addr_.str().c_str(), name_.c_str(), what, errno ? ": " : "", errno ? std::strerror(errno) : "");
        return 1;
    }

    int openInput(const char* which) const {
        return real_input_ ? ::open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC) : fakeSocket(fake_ + "/uinput-" + which);
    }

    int channel(uint16_t psm) const {
        if (!fake_.empty()) return fakeSocket(fake_ + "/device-" + std::to_string(psm));
        const int s = ::socket(PF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BLUETOOTH_PROTO_L2CAP);
        if (s < 0) return -1;
        sockaddr_l2cap l{};
        l.l2cap_len = sizeof(l);
        l.l2cap_family = AF_BLUETOOTH;
        l.l2cap_bdaddr_type = BDADDR_BREDR;
        if (::bind(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) == 0) {
            l.l2cap_psm = htole16(psm);
            std::memcpy(&l.l2cap_bdaddr, addr_.b.data(), 6);
            if (::connect(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) == 0) return s;
        }
        const int why = errno;
        ::close(s);
        errno = why;
        return -1;
    }

    // Its service record's answer, read in a process of its own too, in capability mode.
    std::vector<uint8_t> askWhatItIs() const {
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) return {};
        const pid_t pid = ::fork();
        if (pid == 0) {
            ::alarm(20);
            uint8_t buf[hid::Reader::kMaxDescriptor + 64];
            uint8_t other[sizeof(buf)];
            std::span<const uint8_t> list, starts;
            size_t len = 0, starts_len = 0;
            if (!fake_.empty()) {
                const int f = ::open((fake_ + "/sdp").c_str(), O_RDONLY | O_CLOEXEC), g = ::open((fake_ + "/sdp-starts").c_str(), O_RDONLY | O_CLOEXEC);
                if (const ssize_t n = f >= 0 && ::cap_enter() == 0 ? ::read(f, buf, sizeof(buf)) : 0; n > 0) len = static_cast<size_t>(n);
                if (const ssize_t n = g >= 0 ? ::read(g, other, sizeof(other)) : 0; n > 0) starts_len = static_cast<size_t>(n);
                list = {buf, len};
                starts = {other, starts_len};
            } else {
                bdaddr_t any{}, it;
                std::memcpy(&it, addr_.b.data(), 6);
                void* sdp = ::sdp_open(&any, &it);
                uint16_t service = SDP_SERVICE_CLASS_HUMAN_INTERFACE_DEVICE;
                uint32_t attr = SDP_ATTR_RANGE(hid::kReconnectInitiate, hid::kDescriptorList);
                sdp_attr_t v[2] = {{SDP_ATTR_INVALID, 0, sizeof(other), other}, {SDP_ATTR_INVALID, 0, sizeof(buf), buf}};
                if (sdp && ::sdp_error(sdp) == 0 && (::cap_enter() == 0 || errno == ENOSYS) &&
                    ::sdp_search(sdp, 1, &service, 1, &attr, 2, v) == 0)
                    for (const auto& x : v) {          // (one that isn't there is left out: either can be the first)
                        if (x.flags != SDP_ATTR_OK) continue;
                        const std::span<const uint8_t> is(x.value, std::min<size_t>(x.vlen, sizeof(buf)));
                        if (x.attr == hid::kReconnectInitiate) starts = is;
                        else if (x.attr == hid::kDescriptorList) list = is;
                    }
            }
            auto d = hid::reportDescriptor(list);
            const bool fits = !d.empty() && d.size() <= hid::Reader::kMaxDescriptor;
            d.insert(d.begin(), !hid::connectsItself(starts));
            if (fits) (void)::write(p[1], d.data(), d.size());
            ::_exit(0);
        }
        ::close(p[1]);
        std::vector<uint8_t> out;
        uint8_t buf[1024];
        if (pid > 0) {
            for (ssize_t n; (n = ::read(p[0], buf, sizeof(buf))) > 0 && out.size() <= hid::Reader::kMaxDescriptor;) out.insert(out.end(), buf, buf + n);
            (void)::waitpid(pid, nullptr, 0);
        }
        ::close(p[0]);
        return out;
    }

    bool make(int fd, const char* tail) const {
        if (!real_input_) return true;
        uinput_setup s{};
        s.id.bustype = BUS_BLUETOOTH;
        std::snprintf(s.name, sizeof(s.name), "%.60s%s", name_.empty() ? "Bluetooth" : name_.c_str(), tail);
        return ::ioctl(fd, UI_DEV_SETUP, &s) == 0 && ::ioctl(fd, UI_DEV_CREATE) == 0;
    }
    bool set(int fd, unsigned long what, int bit) const { return !real_input_ || ::ioctl(fd, what, bit) == 0; }

    bool makeKeyboard(const hid::Reader& r) {
        bool ok = set(keyboard_, UI_SET_EVBIT, EV_KEY);
        for (int c = 0; ok && c < KEY_CNT; ++c) if (r.keys()[static_cast<size_t>(c)]) ok = set(keyboard_, UI_SET_KEYBIT, c);
        lamps_ = !r.lamps(true, true, true).empty();
        if (ok && lamps_) {
            ok = set(keyboard_, UI_SET_EVBIT, EV_LED);
            for (const int l : {LED_NUML, LED_CAPSL, LED_SCROLLL}) ok = ok && set(keyboard_, UI_SET_LEDBIT, l);
        }
        return ok && make(keyboard_, r.mouse() ? " Keyboard" : "");
    }
    bool makeMouse(const hid::Reader& r) const {
        bool ok = set(mouse_, UI_SET_EVBIT, EV_KEY) && set(mouse_, UI_SET_EVBIT, EV_REL);
        for (int c = 0; ok && c < KEY_CNT; ++c) if (r.buttons()[static_cast<size_t>(c)]) ok = set(mouse_, UI_SET_KEYBIT, c);
        // (What one can't do without: a pointer with no left button isn't taken for a mouse.)
        ok = ok && set(mouse_, UI_SET_KEYBIT, BTN_LEFT) && set(mouse_, UI_SET_RELBIT, REL_X) && set(mouse_, UI_SET_RELBIT, REL_Y);
        if (ok && r.wheel()) ok = set(mouse_, UI_SET_RELBIT, REL_WHEEL);
        if (ok && r.sideWheel()) ok = set(mouse_, UI_SET_RELBIT, REL_HWHEEL);
        return ok && make(mouse_, r.keyboard() ? " Mouse" : "");
    }

    void write(const std::vector<hid::Event>& events) const {
        for (const bool mouse : {false, true}) {
            std::vector<input_event> out;
            const auto add = [&](uint16_t type, uint16_t code, int32_t value) {
                input_event e{};
                e.type = type;
                e.code = code;
                e.value = value;
                out.push_back(e);
            };
            for (const auto& e : events) if (e.mouse == mouse) add(e.type, e.code, e.value);
            if (out.empty()) continue;
            add(EV_SYN, SYN_REPORT, 0);
            (void)::write(mouse ? mouse_ : keyboard_, out.data(), out.size() * sizeof(input_event));
        }
    }

    void pass(hid::Reader& reader) {
        bool on[3] = {};                              // Num, Caps, Scroll Lock
        for (;;) {
            pollfd p[4] = {{interrupt_, POLLIN, 0}, {control_, POLLIN, 0}, {kLinkChannel, POLLIN, 0}, {lamps_ ? keyboard_ : -1, POLLIN, 0}};
            if (::poll(p, 4, -1) < 0) { if (errno == EINTR) continue; return; }
            uint8_t buf[2048];
            if (p[2].revents) return;                 // xblued went
            if (p[0].revents) {
                const ssize_t n = ::recv(interrupt_, buf, sizeof(buf), 0);
                if (n <= 0) return;
                if (buf[0] == 0xA1) write(reader.feed({buf + 1, static_cast<size_t>(n - 1)}));    // DATA, input
            }
            if (p[1].revents) {
                const ssize_t n = ::recv(control_, buf, sizeof(buf), 0);
                if (n <= 0 || buf[0] == 0x15) return;                                             // (unplugged, as it says)
            }
            if (p[3].revents) {
                input_event e[32];
                const ssize_t n = ::read(keyboard_, e, sizeof(e));
                if (n <= 0 && errno != EAGAIN && errno != EINTR) return;
                bool any = false;
                for (ssize_t i = 0; i < n / static_cast<ssize_t>(sizeof(e[0])); ++i) {
                    const int k = e[i].type != EV_LED ? -1 : e[i].code == LED_NUML ? 0 : e[i].code == LED_CAPSL ? 1 : e[i].code == LED_SCROLLL ? 2 : -1;
                    if (k >= 0) { on[k] = e[i].value != 0; any = true; }
                }
                if (any) {
                    std::vector<uint8_t> out = reader.lamps(on[0], on[1], on[2]);
                    out.insert(out.begin(), 0xA2);                                                // DATA, output
                    (void)::send(interrupt_, out.data(), out.size(), MSG_EOR | MSG_DONTWAIT);
                }
            }
        }
    }

    hci::BdAddr addr_;
    bool came_;
    std::string fake_, name_;
    bool real_input_;             // (a test in a virtual machine may have the real one)
    int keyboard_ = -1, mouse_ = -1, control_ = -1, interrupt_ = -1;
    bool lamps_ = false;
};

}  // namespace fbx::xserver::xblued
