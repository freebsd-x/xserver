#pragma once

// Keyboards and mice, xblued's side: who may connect, and a process for each (hid_link.h).
//
// They connect in three ways. One paired or connected from Settings, we connect to. One that was
// paired before connects to us, when a key is pressed. Anybody nearby can do that too, in the
// name of a keyboard: so a connection is taken only from a paired device, and only once the
// link is encrypted, which takes the key from its pairing. Till then nothing it sends is read.
// And some mice wait to be called: they say so, and are, now and then while they're away.

#include "hid_link.h"
#include "xserver/xblued_adapter.h"

#include <sys/stat.h>
#include <sys/sysctl.h>

#include <climits>
#include <map>
#include <spawn.h>
#include <string>
#include <vector>

extern char** environ;

namespace fbx::xserver::xblued {

class HidHost {
public:
    static constexpr int64_t kWaitMs = 10000;      // for its second channel, and for the link's encryption

    static constexpr int64_t kSoonMs = 1000, kCallMs = 10000, kCallLaterMs = 30000, kCallRarelyMs = 120000;
    static constexpr int kCallsOften = 6, kCallsRefused = 3;

    HidHost(Adapter& ad, std::string kept_in, std::string fake) : ad_(ad), dir_(std::move(kept_in)), fake_(std::move(fake)) {}

    [[nodiscard]] static bool isInput(const Device& d) { return (d.cod >> 8 & 0x1f) == 0x05; }   // (class: peripheral)

    // The adapter's there: listen.
    void open() {
        for (int i = 0; i < 2; ++i) if (listen_[i] < 0) listen_[i] = listenOn(i == 0 ? kHidControl : kHidInterrupt);
        up_ = true;
        calls_.clear();
        for (const auto& [a, d] : ad_.devices()) if (isInput(d) && d.paired) noteCalls(a);
    }
    void close() {
        up_ = false;
        while (!links_.empty()) end(links_.begin()->first);
        while (!waiting_.empty()) drop(waiting_.begin()->first);
        for (int& s : listen_) shut(s);
    }

    void fds(std::vector<int>& out) const {
        for (const int s : listen_) if (s >= 0) out.push_back(s);
        for (const auto& [a, l] : links_) out.push_back(l.channel);
    }
    void ready(int fd, int64_t now) {
        for (int i = 0; i < 2; ++i) if (fd == listen_[i]) { take(i, now); return; }
        for (const auto& [a, l] : links_)
            if (l.channel == fd) { heard(a, fd); return; }
    }
    void onTick(int64_t now) {
        for (auto it = waiting_.begin(); it != waiting_.end();) {
            const hci::BdAddr a = it->first;
            const bool late = now >= it->second.deadline;
            ++it;
            if (late) {
                std::fprintf(stderr, "xblued: %s: the connection wasn't finished, or isn't encrypted: refused\n", a.str().c_str());
                drop(a);
            }
        }
        if (!up_) return;
        for (auto& [a, c] : calls_) {
            const auto d = ad_.devices().find(a);
            if (c.off || d == ad_.devices().end() || d->second.connected) continue;
            if (c.next < 0) c.next = now + kSoonMs;
            if (now < c.next) continue;
            // (A call takes the radio for some seconds: seldom, while there's sound to carry.)
            bool sound = false;
            for (const auto& [b, o] : ad_.devices()) sound = sound || (o.connected && Adapter::isAudio(o));
            if (!ad_.call(a, now)) c.next = now + kCallMs;      // (busy, or off)
            else c.next = now + (sound ? kCallRarelyMs : ++c.tries < kCallsOften ? kCallMs : kCallLaterMs);
        }
    }
    [[nodiscard]] int pollTimeoutMs(int64_t now) const {
        int64_t t = -1;
        for (const auto& [a, w] : waiting_) { const int64_t left = std::max<int64_t>(0, w.deadline - now); t = t < 0 ? left : std::min(t, left); }
        if (up_) for (const auto& [a, c] : calls_) {
            const auto d = ad_.devices().find(a);
            if (c.off || d == ad_.devices().end() || d->second.connected) continue;
            const int64_t left = std::max<int64_t>(0, c.next - now);
            t = t < 0 ? left : std::min(t, left);
        }
        return static_cast<int>(t);
    }

    // Its link came or went, or its encryption did.
    void onLink(const Device& d) {
        if (isInput(d) && d.paired) {      // (said, so that one that doesn't work can be looked into)
            if (d.connected) std::fprintf(stderr, "xblued: %s: link %s\n", d.addr.str().c_str(), d.encrypted ? "encrypted" : "not encrypted");
            else std::fprintf(stderr, "xblued: %s: link ended (0x%02x)%s\n", d.addr.str().c_str(), d.gone_why, links_.contains(d.addr) ? "" : ", and it wasn't in use");
        }
        if (const auto c = calls_.find(d.addr); c != calls_.end()) {
            // (Three links in a row that never got as far as its key: it's no use to go on.)
            if (d.encrypted) c->second = {.met = true};
            else if (!d.connected) {
                c->second.next = -1;
                if (!std::exchange(c->second.met, false) && ++c->second.refused >= kCallsRefused) c->second.off = true;
            }
        }
        if (!d.connected || !d.encrypted) {
            end(d.addr);
            if (!d.connected) drop(d.addr);
            return;
        }
        if (waiting_.contains(d.addr)) settle(d.addr);
        else if (d.ours) connectTo(d);
    }
    void connectTo(const Device& d) {
        if (isInput(d) && d.paired && d.connected && d.encrypted && !links_.contains(d.addr) && !waiting_.contains(d.addr)) start(d, -1, -1);
    }
    // Disconnected by the user: it isn't called till it's connected again.
    void leave(const hci::BdAddr& a) { if (const auto c = calls_.find(a); c != calls_.end()) c->second.off = true; }
    // Forgotten, or paired anew: nothing of it is kept.
    void forget(const hci::BdAddr& a) {
        end(a);
        drop(a);
        calls_.erase(a);
        (void)::unlink(keptAs(a).c_str());
    }

private:
    struct Link { pid_t pid = -1; int channel = -1; };
    struct Waiting { int fd[2] = {-1, -1}; int64_t deadline = 0; bool asked = false; };

    struct Call { int64_t next = -1; int tries = 0, refused = 0; bool met = false, off = false; };

    // One that waits to be called, as it said itself.
    void noteCalls(const hci::BdAddr& a) {
        const auto is = keptOf(a);
        if (!is.empty() && is[0] == 1) calls_[a] = {.met = ad_.devices().contains(a) && ad_.devices().at(a).encrypted};
    }

    static void shut(int& fd) { if (fd >= 0) ::close(fd); fd = -1; }

    int listenOn(uint16_t psm) {
        int s = -1;
        bool ok = false;
        if (!fake_.empty()) {
            sockaddr_un a{};
            a.sun_family = AF_UNIX;
            std::snprintf(a.sun_path, sizeof(a.sun_path), "%s/host-%u", fake_.c_str(), psm);
            (void)::unlink(a.sun_path);
            s = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            ok = s >= 0 && ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0 && ::listen(s, 4) == 0;
        } else {
            s = ::socket(PF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, BLUETOOTH_PROTO_L2CAP);
            sockaddr_l2cap l{};
            l.l2cap_len = sizeof(l);
            l.l2cap_family = AF_BLUETOOTH;
            l.l2cap_bdaddr_type = BDADDR_BREDR;
            l.l2cap_psm = htole16(psm);
            ok = s >= 0 && ::bind(s, reinterpret_cast<sockaddr*>(&l), sizeof(l)) == 0 && ::listen(s, 4) == 0;
        }
        if (ok) return s;
        std::fprintf(stderr, "xblued: can't wait for keyboards and mice (%u): %s\n", psm, std::strerror(errno));
        shut(s);
        return -1;
    }

    void take(int which, int64_t now) {
        hci::BdAddr a{};
        int s = -1;
        if (!fake_.empty()) {
            s = ::accept4(listen_[which], nullptr, nullptr, SOCK_CLOEXEC);
            pollfd p{s, POLLIN, 0};
            if (s >= 0 && (::poll(&p, 1, 1000) != 1 || ::recv(s, a.b.data(), 6, 0) != 6)) shut(s);
        } else {
            sockaddr_l2cap l{};
            socklen_t len = sizeof(l);
            s = ::accept4(listen_[which], reinterpret_cast<sockaddr*>(&l), &len, SOCK_CLOEXEC);
            std::memcpy(a.b.data(), &l.l2cap_bdaddr, 6);
        }
        if (s < 0) return;
        const auto it = ad_.devices().find(a);
        if (it == ad_.devices().end() || !it->second.paired || !it->second.link_key || !it->second.connected || !isInput(it->second)) {
            std::fprintf(stderr, "xblued: %s isn't a keyboard or mouse paired here: refused\n", a.str().c_str());
            shut(s);
            return;
        }
        if (which == 0) { end(a); drop(a); }                // (connected anew: the one before is over)
        else if (!waiting_.contains(a)) { shut(s); return; }   // (the control channel comes first)
        Waiting& w = waiting_[a];
        shut(w.fd[which]);
        w.fd[which] = s;
        w.deadline = now + kWaitMs;
        settle(a);
        if (const auto still = waiting_.find(a); still != waiting_.end() && !it->second.encrypted && !std::exchange(still->second.asked, true)) ad_.secure(a, now);
    }

    // Both channels, and the link encrypted: it's in.
    void settle(const hci::BdAddr& a) {
        const auto w = waiting_.find(a);
        const auto d = ad_.devices().find(a);
        if (w == waiting_.end() || d == ad_.devices().end() || !d->second.encrypted || w->second.fd[0] < 0 || w->second.fd[1] < 0) return;
        const int control = w->second.fd[0], interrupt = w->second.fd[1];
        waiting_.erase(w);
        start(d->second, control, interrupt);
    }

    void drop(const hci::BdAddr& a) {
        const auto w = waiting_.find(a);
        if (w == waiting_.end()) return;
        for (int& fd : w->second.fd) shut(fd);
        waiting_.erase(w);
    }

    void end(const hci::BdAddr& a) {
        const auto l = links_.find(a);
        if (l == links_.end()) return;
        const Link was = l->second;
        links_.erase(l);
        // (Its input devices go with it, and with them whatever key was held.)
        ::kill(was.pid, SIGTERM);
        (void)::waitpid(was.pid, nullptr, 0);
        ::close(was.channel);
    }

    void heard(const hci::BdAddr a, int fd) {
        uint8_t buf[1 + hid::Reader::kMaxDescriptor];
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0) {
            keep(a, {buf, static_cast<size_t>(n)});
            noteCalls(a);
        } else end(a);
    }

    // The control and interrupt channels it came by (given away), or -1 to connect to it.
    void start(const Device& d, int control, int interrupt) {
        int pair[2] = {-1, -1}, up[3] = {-1, -1, -1};
        std::string self = selfPath();
        pid_t pid = -1;
        if (!self.empty() && ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0) {
            // (Out of the way of 3 to 5 first.)
            const int from[3] = {pair[1], control, interrupt};
            for (int i = 0; i < 3; ++i) if (from[i] >= 0) up[i] = ::fcntl(from[i], F_DUPFD_CLOEXEC, 16);
            posix_spawn_file_actions_t fa;
            posix_spawn_file_actions_init(&fa);
            for (int i = 0; i < 3; ++i) if (up[i] >= 0) posix_spawn_file_actions_adddup2(&fa, up[i], kLinkChannel + i);
            posix_spawn_file_actions_addclosefrom_np(&fa, control >= 0 ? 6 : 4);
            std::string who = d.addr.str(), how = control >= 0 ? "came" : "go", input = "--input";
            char* argv[] = {self.data(), input.data(), who.data(), how.data(), fake_.data(), nullptr};
            if (::posix_spawn(&pid, self.c_str(), &fa, nullptr, argv, environ) != 0) pid = -1;
            posix_spawn_file_actions_destroy(&fa);
        }
        for (int fd : {pair[1], control, interrupt, up[0], up[1], up[2]}) shut(fd);
        if (pid < 0) {
            std::fprintf(stderr, "xblued: %s: can't be started\n", d.addr.str().c_str());
            shut(pair[0]);
            return;
        }
        std::vector<uint8_t> first(kLinkName);
        std::memcpy(first.data(), d.name.data(), std::min(d.name.size(), kLinkName - 1));
        if (const auto is = keptOf(d.addr); is.size() > 1) first.insert(first.end(), is.begin() + 1, is.end());
        (void)::send(pair[0], first.data(), first.size(), MSG_EOR | MSG_NOSIGNAL);
        links_[d.addr] = {pid, pair[0]};
    }

    static std::string selfPath() {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
        char path[PATH_MAX];
        size_t len = sizeof(path);
        return ::sysctl(mib, 4, path, &len, nullptr, 0) == 0 ? path : "";
    }

    // Whether it waits to be called (a byte) and its report descriptor, kept: a keyboard that connects by itself may not say it again.
    [[nodiscard]] std::string keptAs(const hci::BdAddr& a) const {
        std::string n = dir_ + "/hid-";
        for (const char c : a.str()) if (c != ':') n += c;
        return n;
    }
    [[nodiscard]] std::vector<uint8_t> keptOf(const hci::BdAddr& a) const {
        std::vector<uint8_t> d(1 + hid::Reader::kMaxDescriptor);
        const int fd = ::open(keptAs(a).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        const ssize_t n = fd >= 0 ? ::read(fd, d.data(), d.size()) : 0;
        if (fd >= 0) ::close(fd);
        d.resize(n > 0 ? static_cast<size_t>(n) : 0);
        return d;
    }
    void keep(const hci::BdAddr& a, std::span<const uint8_t> d) const {
        const std::string to = keptAs(a), next = to + ".tmp";
        (void)::unlink(next.c_str());
        const int fd = ::open(next.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return;
        const bool ok = ::write(fd, d.data(), d.size()) == static_cast<ssize_t>(d.size());
        if (::close(fd) != 0 || !ok || ::rename(next.c_str(), to.c_str()) != 0) (void)::unlink(next.c_str());
    }

    Adapter& ad_;
    std::string dir_, fake_;
    int listen_[2] = {-1, -1};
    std::map<hci::BdAddr, Link> links_;
    std::map<hci::BdAddr, Waiting> waiting_;
    bool up_ = false;
    std::map<hci::BdAddr, Call> calls_;
};

}  // namespace fbx::xserver::xblued
