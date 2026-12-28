// xinstalld — puts FreeBSD-X on a disk: the installer's root part.
//
//   xinstalld disks                is this the live stick, then the disks, one a line:
//                                  name, bytes, why not, model, serial number
//   xinstalld run     < answers    install; for xsessiond, on the live stick only
//   xinstalld dry-run < answers    the same without touching a disk: what it would run,
//                                  with made-up progress (tests, and trying the pages)
//
// It refuses to install unless this system is the live stick (/etc/freebsdx-live).
// How it goes is in /var/run/freebsdx-install (Status::text), the whole story in
// /var/log/freebsdx-install.log; no password is in either. SIGTERM cancels.

#include "xserver/async_shell.h"
#include "xserver/install_ops.h"
#include "xserver/usb_eject.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <libgeom.h>

#include <fstream>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/pciio.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace fbx::xserver::install;

namespace {

constexpr const char* kLiveMark = "/etc/freebsdx-live";
constexpr const char* kUsbOnly = "/etc/freebsdx-live-usb-only";     // made to install on USB drives alone
constexpr const char* kPackages = "/usr/local/share/freebsdx-live/repos";
constexpr const char* kExtras = "/usr/local/share/freebsdx-live/extras";    // one package name a line

const char* config(const gconf& c, const char* name) {
    const gconfig* g = nullptr;
    LIST_FOREACH(g, &c, lg_config)
        if (std::strcmp(g->lg_name, name) == 0) return g->lg_val;
    return nullptr;
}

// The DISK providers under `p`: itself, or what its geom is made of.
void below(const gprovider* p, std::set<std::string>& out) {
    if (!p || !p->lg_geom) return;
    if (std::strcmp(p->lg_geom->lg_class->lg_name, "DISK") == 0) { out.insert(p->lg_name); return; }
    const gconsumer* c = nullptr;
    LIST_FOREACH(c, &p->lg_geom->lg_consumer, lg_consumer) below(c->lg_provider, out);
}

// Was Windows on this computer (on any disk but the stick)? Asked before anything is erased.
bool windowsWasHere() {
    gmesh mesh{};
    if (geom_gettree(&mesh) != 0) return false;
    bool yes = false;
    const gclass* cl = nullptr;
    const ggeom* gp = nullptr;
    const gprovider* pp = nullptr;
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) {
        if (std::strcmp(cl->lg_name, "PART") != 0) continue;
        LIST_FOREACH(gp, &cl->lg_geom, lg_geom) LIST_FOREACH(pp, &gp->lg_provider, lg_provider) {
            const char* type = config(pp->lg_config, "type");
            const char* attrib = config(pp->lg_config, "attrib");
            yes = yes || (type && windowsPartition(type, attrib && std::strstr(attrib, "active")));
        }
    }
    geom_deletetree(&mesh);
    return yes;
}

// Which disks are on USB. Only root may ask that, and only root installs. For the list, asked for
// as the person, the name says it: "da" is USB on a laptop or a PC (or a server's SAS disk: that
// one is then refused, or taken for the computer's own, when root looks).
std::vector<std::string> onUsb() {
    return fbx::xserver::usbeject::usbDisks(fbx::xserver::spawnArgvCapture({"/sbin/camcontrol", "devlist", "-v"}, {.timeout_sec = 10}));
}

std::vector<Disk> disks() {
    std::vector<Disk> out;
    const bool root = ::geteuid() == 0;
    const std::vector<std::string> usb = root ? onUsb() : std::vector<std::string>{};
    gmesh mesh{};
    if (geom_gettree(&mesh) != 0) return out;
    // Which disks what's mounted is on, whatever name it was mounted by (a label…).
    std::set<std::string> live, mounted;
    struct statfs* fs = nullptr;
    const int n = ::getmntinfo(&fs, MNT_NOWAIT);
    const gclass* cl = nullptr;
    const ggeom* gp = nullptr;
    const gprovider* pp = nullptr;
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) LIST_FOREACH(gp, &cl->lg_geom, lg_geom)
        LIST_FOREACH(pp, &gp->lg_provider, lg_provider)
            for (int i = 0; i < n; ++i)
                if (std::string("/dev/") + pp->lg_name == fs[i].f_mntfromname)
                    below(pp, std::strcmp(fs[i].f_mntonname, "/") == 0 ? live : mounted);
    LIST_FOREACH(cl, &mesh.lg_class, lg_class) {
        if (std::strcmp(cl->lg_name, "DISK") != 0) continue;
        LIST_FOREACH(gp, &cl->lg_geom, lg_geom) LIST_FOREACH(pp, &gp->lg_provider, lg_provider) {
            Disk d;
            d.name = pp->lg_name;
            d.bytes = static_cast<uint64_t>(pp->lg_mediasize);
            if (const char* m = config(pp->lg_config, "descr")) d.model = diskWords(m, kModelMost);
            if (const char* i = config(pp->lg_config, "ident"); i && std::strcmp(i, "(null)") != 0) d.serial = diskWords(i, kSerialMost);
            d.live = live.contains(d.name);
            d.usb = root ? std::ranges::find(usb, d.name) != usb.end() : d.name.starts_with("da");
            // Open for writing or by one alone: mounted, swapped to, or a pool's (r1w1e2).
            const char* mode = pp->lg_mode ? pp->lg_mode : "";
            const char* w = std::strchr(mode, 'w');
            const char* e = std::strchr(mode, 'e');
            d.in_use = mounted.contains(d.name) || !w || !e || std::atoi(w + 1) != 0 || std::atoi(e + 1) != 0;
            if (!d.live && !d.in_use) {
                const int fd = ::open(("/dev/" + d.name).c_str(), O_RDWR | O_CLOEXEC);
                if (fd >= 0) ::close(fd);
                else d.read_only = errno == EROFS || errno == EPERM;
            }
            if (goodDiskName(d.name)) out.push_back(std::move(d));
        }
    }
    geom_deletetree(&mesh);
    std::ranges::sort(out, {}, &Disk::name);
    return out;
}

// The first display chip's PCI numbers ({0, 0}: none, or not to be read). The one the firmware
// uses (a VGA one) before another.
std::pair<uint32_t, uint32_t> displayChip() {
    const int fd = ::open("/dev/pci", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {0, 0};
    pci_match_conf want{};
    want.pc_class = 0x03;                       // display
    want.flags = PCI_GETCONF_MATCH_CLASS;
    pci_conf found[8]{};
    pci_conf_io io{};
    io.pat_buf_len = sizeof(want); io.num_patterns = 1; io.patterns = &want;
    io.match_buf_len = sizeof(found); io.matches = found;
    const bool ok = ::ioctl(fd, PCIOCGETCONF, &io) == 0 && io.status != PCI_GETCONF_ERROR;
    ::close(fd);
    const pci_conf* chip = nullptr;
    for (uint32_t i = 0; ok && i < io.num_matches; ++i)
        if (!chip || (chip->pc_subclass != 0 && found[i].pc_subclass == 0)) chip = &found[i];
    return chip ? std::pair<uint32_t, uint32_t>{chip->pc_vendor, chip->pc_device} : std::pair<uint32_t, uint32_t>{0, 0};
}

// Did a BIOS start the computer, and not UEFI? What would be put on the disk was never tried
// there, and FreeBSD's own BIOS loader shows no graphics: nothing is erased for that.
bool startedByBios() {
    char how[16] = "";
    size_t len = sizeof(how) - 1;
    return ::sysctlbyname("machdep.bootmethod", how, &len, nullptr, 0) == 0 && std::strcmp(how, "BIOS") == 0;
}

int usage() {
    std::fprintf(stderr, "usage: xinstalld disks | run | dry-run   (the answers on standard input)\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    const std::string what = argc == 2 ? argv[1] : "";
    if (what == "disks") {
        std::printf("live\t%d\n", ::access(kLiveMark, F_OK) == 0 ? 1 : 0);
        std::printf("bios\t%d\n", startedByBios() ? 1 : 0);
        const bool usb_only = ::access(kUsbOnly, F_OK) == 0;
        for (const auto& d : disks())
            std::printf("%s\t%ju\t%s\t%s\t%s\n", d.name.c_str(), static_cast<uintmax_t>(d.bytes), whyNot(d, 0, usb_only).c_str(), d.model.c_str(), d.serial.c_str());
        return 0;
    }
    if (what != "run" && what != "dry-run") return usage();
    const bool dry = what == "dry-run";
    if (!dry && ::geteuid() != 0) { std::fprintf(stderr, "xinstalld: only root installs\n"); return 1; }
    if (!dry && ::access(kLiveMark, F_OK) != 0) {
        std::fprintf(stderr, "xinstalld: this isn't the live stick: nothing done\n");
        return 1;
    }
    // Where to say how it goes: in a dry run somewhere of the caller's (FBX_INSTALL_DIR).
    std::string status = "/var/run/freebsdx-install", log = "/var/log/freebsdx-install.log";
    if (dry) {
        const char* d = std::getenv("FBX_INSTALL_DIR");
        if (!d || *d != '/') { std::fprintf(stderr, "xinstalld: dry-run needs FBX_INSTALL_DIR, a folder\n"); return 2; }
        status = std::string(d) + "/freebsdx-install";
        log = std::string(d) + "/freebsdx-install.log";
    }
    struct sigaction sa{};
    sa.sa_handler = onTerm;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);
    ::umask(022);

    std::string wrong;
    const char* clock_why = "";
    std::string text = everythingFrom(STDIN_FILENO);
    auto answers = readAnswers(text, wrong);
    ::explicit_bzero(text.data(), text.size());
    std::vector<std::string> bad;
    if (!answers) bad.push_back("The answer \"" + wrong + "\" isn't understood");
    else {
        uint64_t mem = 0;
        size_t len = sizeof(mem);
        (void)::sysctlbyname("hw.physmem", &mem, &len, nullptr, 0);
        answers->memory = mem;
        answers->packages = kPackages;
        answers->recovery_bytes = recoveryBytes(answers->disk_bytes);
        if (!dry) {
            std::ifstream more(kExtras);
            for (std::string name; std::getline(more, name);)
                if (!name.empty()) answers->extras.push_back(name);
        }
        if (!dry) {
            const auto [vendor, device] = displayChip();
            answers->drivers = driversFor(vendor, device);
        }
        const bool said = answers->clock_local;
        answers->clock_local = said || (!dry && windowsWasHere());
        clock_why = said ? "as asked: the computer's clock is taken as local time"
                  : answers->clock_local ? "Windows was here: the computer's clock is taken as local time" : "";
        // A dry run may name any disk: it's never opened.
        const auto there = dry ? std::vector<Disk>{{answers->disk, answers->disk_model, answers->disk_bytes, false, false, false, answers->disk_serial,
                                                    answers->disk.starts_with("da")}} : disks();
        if (const auto d = std::ranges::find(there, answers->disk, &Disk::name); d != there.end() && d->usb) {
            char mark[9];
            std::snprintf(mark, sizeof(mark), "%08x", ::arc4random());
            answers->mark = mark;
            answers->recovery_bytes = 0;
        }
        bad = problems(*answers, there, !dry && ::access(kUsbOnly, F_OK) == 0);
        if (!dry && startedByBios()) bad.insert(bad.begin(), "This computer starts with a BIOS: it can't be installed on yet");
    }
    const auto finish = [&](RunOps& ops) {
        if (!bad.empty()) {
            Status s;
            s.state = Status::State::Failed;
            s.error = bad.front();
            for (const auto& b : bad) { ops.log("refused: " + b); std::fprintf(stderr, "xinstalld: %s\n", b.c_str()); }
            ops.publish(s);
            return 1;
        }
        const auto steps = plan(*answers);
        ops.log(dry ? "a dry run: nothing is done" : "installing on " + answers->disk);
        if (!answers->mark.empty()) ops.log("a USB drive: its system is called " + answers->pool() + ", and the computer's list of what it starts stays as it is");
        if (*clock_why) ops.log(clock_why);
        return execute(steps, ops, letGo(*answers)).state == Status::State::Done ? 0 : 1;
    };
    if (dry) { DryOps ops(status, log); return finish(ops); }
    RealOps ops(status, log);
    return finish(ops);
}
