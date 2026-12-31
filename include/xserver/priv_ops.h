#pragma once

#include "xserver/pin.h"
#include "xserver/modem_ops.h"
#include "xserver/dns_resolver.h"
#include "xserver/disk_ops.h"
#include "xserver/usb_eject.h"
#include "xserver/usb_media.h"
#include "xserver/vpn_conf.h"
#include "xserver/account_ops.h"
#include "xserver/install_run.h"
#include "xserver/recovery_plan.h"
#include "xserver/first_person.h"
#include "xserver/printer_ops.h"
#include "xserver/share_listener.h"
#include <string_view>

// The privilege broker's allowlist + argument validator — the security boundary
// between the unprivileged compositor and the root xsessiond daemon. A broker
// differs from a setuid-anything helper precisely in this: it performs a FIXED
// set of named verbs with VALIDATED arguments, never an arbitrary command. Both
// the client and the daemon validate through here; the daemon NEVER acts on a
// verb/arg pair that fails validateOp(). Pure / dependency-free / unit-testable.
namespace fbx::xserver::privops {

// Allowlisted verbs. Anything not here is rejected.
inline constexpr const char* kResolvConfWrite  = "resolvconf.write";   // arg = resolv.conf body
inline constexpr const char* kResolvConfAuto   = "resolvconf.auto";    // arg = "1": the network's own servers again
inline constexpr const char* kFirewallEnable   = "firewall.enable";    // arg = "1" (enable) / "0" (disable)
inline constexpr const char* kKmodUnload       = "kmod.unload";        // arg = module name
inline constexpr const char* kServiceStart     = "service.start";      // arg = rc script name
inline constexpr const char* kServiceStop      = "service.stop";       // arg = rc script name
inline constexpr const char* kZfsScrub         = "zfs.scrub";          // arg = pool name
inline constexpr const char* kBeActivate       = "be.activate";        // arg = boot environment name
inline constexpr const char* kBeDestroy        = "be.destroy";         // arg = boot environment name
inline constexpr const char* kJailRemove       = "jail.remove";        // arg = decimal jid
inline constexpr const char* kFirewallState    = "firewall.state";     // arg = "1": is pf on? Answers 1 or 0; changes nothing
inline constexpr const char* kFirewallBlockIn  = "firewall.blockin";   // arg = "1": load the block-all-inbound ruleset
inline constexpr const char* kWlanState        = "net.wlan";           // arg = "wlanN:0" (down) / "wlanN:1" (up)
inline constexpr const char* kAdBlockApply     = "adblock.apply";      // arg = "1" (apply the user's list) / "0" (remove)
inline constexpr const char* kPowerSuspend     = "power.suspend";      // arg = "3": sleep (S3)
inline constexpr const char* kUpdateCheck      = "update.check";       // arg = "1": look for a new FreeBSD-X
inline constexpr const char* kUpdateInstall    = "update.install";     // arg = "1": install it
inline constexpr const char* kSharesInstall    = "shares.install";     // arg = "1": install freebsd-x-shares
inline constexpr const char* kUsbEject         = "usb.eject";          // arg = "bus.address" of a USB drive
inline constexpr const char* kWifiForget       = "wifi.forget";        // arg = the network's name in hex
inline constexpr const char* kWifiAuto         = "wifi.autoconnect";   // arg = "0:" / "1:" + the name in hex

inline constexpr const char* kPowerOff         = "power.off";          // arg = "1": power this computer off
inline constexpr const char* kPowerRestart     = "power.restart";      // arg = "1": restart this computer; "recovery": into Recovery, once
inline constexpr const char* kWifiSave         = "wifi.save";          // arg = the name in hex + ":" + its key (64 hex digits; none: open)
inline constexpr const char* kDiskMount        = "disk.mount";         // arg = a partition ("da0s1"): mounted in /media
inline constexpr const char* kDiskUnmount      = "disk.unmount";       // arg = a partition
inline constexpr const char* kDiskFormat       = "disk.format";        // arg = "<partition>:<ufs|fat32|xtfs>:<label>"
inline constexpr const char* kDiskErase        = "disk.erase";         // the same of a whole disk: one partition in place of all
inline constexpr const char* kPowerProfile     = "power.profile";      // arg = "performance" / "balanced" / "saver"
inline constexpr const char* kVpnImport        = "vpn.import";         // arg = a name, a line end, a WireGuard configuration
inline constexpr const char* kVpnUp            = "vpn.up";             // arg = a name; none: the first there is
inline constexpr const char* kVpnDown          = "vpn.down";           // arg = a name; none: all that vpn.up started
inline constexpr const char* kZfsSnapshot      = "zfs.snapshot";       // arg = "1": of the caller's home folder's dataset
inline constexpr const char* kDiskName         = "disk.name";          // arg = a partition: what it's formatted as, and (1) its XTFS volume's name in kNamesFolder; 0: none
inline constexpr const char* kDiskPassword     = "disk.password";      // arg = current + "\n" + new: the encrypted system disk's; none: is it encrypted?
inline constexpr const char* kPrinterRemove    = "printer.remove";     // arg = a printer's name in the printers file
inline constexpr const char* kSharingSet       = "sharing.set";        // arg = the caller's "share" lines (share_listener.h), all of them; none: nothing shared
inline constexpr const char* kPrinterAdd       = "printer.add";        // arg = printerops::write()'s lines: a printer on the network, to print to
// Phones and cameras (usb_media.h): the device handed to the user, whose xmtp talks to it.
inline constexpr const char* kMediaGrant       = "media.grant";        // arg = "bus.address": a phone (2) or camera (3) → the caller's
// The live stick's installer (install_run.h, daemons/xinstalld); refused anywhere else.
inline constexpr const char* kInstallStart     = "install.start";      // arg = the answers, name=value a line
inline constexpr const char* kInstallCancel    = "install.cancel";     // arg = "1"
// A computer that nobody uses yet (first_person.h): the sign-in screen alone, once.
inline constexpr const char* kFirstPerson      = "computer.first";     // arg = firstperson::read()'s lines
// Recovery's (recovery_plan.h, daemons/xrecoverd), on the recovery partition; refused anywhere else.
inline constexpr const char* kRecoveryLook     = "recovery.look";      // arg = "1"
inline constexpr const char* kRecoveryDisk     = "recovery.disk";      // arg = the encrypted disk's password
inline constexpr const char* kRecoveryUnlock   = "recovery.unlock";    // arg = "login\npassword"
inline constexpr const char* kRecoveryStart    = "recovery.start";     // arg = readAsk()'s lines
inline constexpr const char* kRecoveryCancel   = "recovery.cancel";    // arg = "1"
// Accounts (#37; account_ops.h says what each takes).
inline constexpr const char* kAccountPicture   = "account.picture";    // arg = "1" (the caller's chosen picture) / "0" (none)
inline constexpr const char* kAccountName      = "account.name";       // arg = the caller's new full name
inline constexpr const char* kAccountPassword  = "account.password";   // arg = current + "\n" + new: the caller's own
inline constexpr const char* kAccountSharing   = "account.sharing";    // arg = sign-in password + "\n" + sharing one (none: removed); no arg: is there one?
inline constexpr const char* kAccountPin       = "account.pin";        // arg = sign-in password + "\n" + PIN (none: removed); no arg: is there one?
inline constexpr const char* kAccountAdd       = "account.add";        // arg = "login:0|1:full name" + "\n" + password
inline constexpr const char* kAccountRemove    = "account.remove";     // arg = "login:0|1" (1: their files go too)

inline bool knownVerb(std::string_view v) noexcept {
    return v == kResolvConfWrite || v == kResolvConfAuto ||
           v == kFirewallEnable  || v == kFirewallState || v == kKmodUnload ||
           v == kServiceStart    || v == kServiceStop ||
           v == kZfsScrub        || v == kBeActivate || v == kBeDestroy ||
           v == kJailRemove      || v == kFirewallBlockIn || v == kWlanState ||
           v == kAdBlockApply    || v == kPowerSuspend ||
           v == kUpdateCheck     || v == kUpdateInstall || v == kSharesInstall ||
           v == kUsbEject        || v == kWifiForget || v == kWifiAuto || v == kWifiSave ||
           v == kPowerOff        || v == kPowerRestart ||
           v == kDiskMount       || v == kDiskUnmount || v == kDiskFormat || v == kDiskErase || v == kDiskName || v == kDiskPassword ||
           v == kPowerProfile    || v == kVpnImport || v == kVpnUp || v == kVpnDown ||
           v == kZfsSnapshot     || v == kPrinterAdd || v == kPrinterRemove || v == kSharingSet ||
           v == kMediaGrant      || v == kInstallStart || v == kInstallCancel ||
           v == kRecoveryLook    || v == kRecoveryDisk || v == kRecoveryUnlock || v == kRecoveryStart || v == kRecoveryCancel ||
           v == kFirstPerson     ||
           v == kAccountPicture  || v == kAccountName || v == kAccountPassword || v == kAccountSharing || v == kAccountPin ||
           v == kAccountAdd      || v == kAccountRemove ||
           v == modemops::kModemPin || v == modemops::kModemConnect || v == modemops::kModemDisconnect ||
           v == modemops::kModemRoute;
}

// What carries a password: scrubbed once done, and never written anywhere.
inline bool carriesPassword(std::string_view v) noexcept {
    return v == kAccountPassword || v == kAccountSharing || v == kAccountPin || v == kDiskPassword || v == kAccountAdd || v == kInstallStart || v == kFirstPerson ||   // (a hash of one)
           v == kRecoveryDisk || v == kRecoveryUnlock || v == kRecoveryStart ||
           v == modemops::kModemPin || v == modemops::kModemConnect;   // (a SIM's PIN, an APN's password)
}

// A name passed to a root command as its own argv element: 1..max chars from
// [A-Za-z0-9_-] plus `extra`, starting with an alphanumeric so it can never be
// read as a flag. No '/', whitespace or shell metacharacters.
inline bool safeName(std::string_view arg, size_t max, std::string_view extra) noexcept {
    if (arg.empty() || arg.size() > max) return false;
    auto alnum = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    if (!alnum(arg.front())) return false;
    for (char c : arg)
        if (!alnum(c) && c != '_' && c != '-' && extra.find(c) == std::string_view::npos)
            return false;
    return true;
}

// A Wi-Fi network's name in hex: 1-32 bytes, so it can hold anything a name can
// (spaces, quotes, line ends) without being read as anything else.
inline bool ssidHexArg(std::string_view h) noexcept {
    if (h.empty() || h.size() > 64 || h.size() % 2) return false;
    for (char c : h)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// rc services the desktop session itself depends on. Stopping (or restarting)
// them from a Settings panel would kill the session, so the broker refuses.
// Services the broker won't start/stop: the session's own (stopping them
// ends the desktop) and the system's security record/defence — the audit
// trail and brute-force blocking. Stopping those is for root, not for a
// password-less request from the seat user.
inline bool sessionCriticalService(std::string_view name) noexcept {
    return name == "xsessiond" || name == "seatd" || name == "auditd" || name == "blacklistd";
}

// Kernel modules the broker won't unload: MAC security policies (unloading one
// silently drops system security rules), packet filters (the firewall has its
// own setting, which keeps pf consistent), and the GPU/DRM and input drivers
// the session itself runs on. A ".ko" suffix is ignored, so "mac_portacl.ko"
// is "mac_portacl".
inline bool protectedModule(std::string_view name) noexcept {
    if (name.size() > 3 && name.substr(name.size() - 3) == ".ko") name.remove_suffix(3);
    auto starts = [&](std::string_view p) { return name.substr(0, p.size()) == p; };
    if (starts("mac_")) return true;                                      // MAC policies
    for (std::string_view m : {"pf", "pflog", "pfsync", "ipfw", "ipfw_nat", "ipfw_nat64",
                               "ipfw_nptv6", "ipfilter", "ipl", "ipdivert"})       // packet filters
        if (name == m) return true;
    if (starts("drm") || starts("linuxkpi") || starts("nvidia") || starts("amdgpu"))
        return true;                                                      // GPU stack
    for (std::string_view m : {"i915kms", "radeonkms", "ttm", "dmabuf", "lindebugfs",
                               "evdev", "uinput", "hidbus", "hkbd", "hms", "hmt", "hgame",
                               "usbhid", "ukbd", "ums", "psm", "atkbdc", "kbdmux"})   // display + input
        if (name == m) return true;
    return false;
}

// True only when `verb` is known AND `arg` is safe for it. This is the gate the
// daemon honours before doing anything as root.
// Each person's own desktop (xsessiond-design §17): what only an administrator
// (in wheel) may do, said as "Only an administrator can …". The rest is the
// person's at the screen, as on a laptop: sleep, restart, shut down, Wi-Fi,
// VPNs already there, sound, power mode, their own USB sticks, phones, home
// snapshots, picture, name and password, looking for an update. Empty: anyone.
inline std::string_view needsAdministrator(std::string_view verb) noexcept {
    struct Need { const char* verb; const char* what; };
    static constexpr Need kNeeds[] = {
        {kUpdateInstall,   "install updates"},
        {kSharesInstall,   "install the part that opens shared folders"},
        {kInstallStart,    "install FreeBSD-X on a disk"},
        {kInstallCancel,   "stop an installation"},
        {kRecoveryLook,    "repair the installed system"},
        {kRecoveryDisk,    "repair the installed system"},
        {kRecoveryUnlock,  "repair the installed system"},
        {kRecoveryStart,   "repair the installed system"},
        {kRecoveryCancel,  "repair the installed system"},
        {kResolvConfWrite, "change the DNS servers"},
        {kResolvConfAuto,  "change the DNS servers"},
        {kFirewallEnable,  "turn the firewall on or off"},
        {kFirewallBlockIn, "change the firewall"},
        {kAdBlockApply,    "block ads for the whole computer"},
        {kKmodUnload,      "unload a driver"},
        {kServiceStart,    "start a system service"},
        {kServiceStop,     "stop a system service"},
        {kZfsScrub,        "check a ZFS pool"},
        {kBeActivate,      "change the boot environment"},
        {kBeDestroy,       "delete a boot environment"},
        {kJailRemove,      "remove a jail"},
        {kVpnImport,       "add a VPN"},
        {kDiskPassword,    "change the disk's password"},
        {kPrinterAdd,      "add a printer"},
        {kSharingSet,      "share folders with other computers"},
        {kPrinterRemove,   "remove a printer"},
        {kAccountAdd,      "add an account"},
        {kAccountRemove,   "remove an account"},
    };
    for (const auto& n : kNeeds)
        if (verb == n.verb) return n.what;
    return {};
}

inline bool validateOp(std::string_view verb, std::string_view arg) noexcept {
    // A modem (modem_ops.h): the person's at the screen, as Wi-Fi is.
    if (verb == modemops::kModemPin)        return modemops::readPin(arg).has_value();
    if (verb == modemops::kModemConnect)    return modemops::readConnect(arg).has_value();
    if (verb == modemops::kModemDisconnect) return modemops::disconnectOk(arg);
    if (verb == modemops::kModemRoute)      return modemops::disconnectOk(arg);
    if (verb == kAccountPicture)  return accounts::validPictureArg(arg);
    if (verb == kAccountName)     return accounts::validFullName(arg);
    if (verb == kAccountPassword) return accounts::parsePasswordChange(arg).has_value();
    if (verb == kAccountSharing) {
        if (arg.empty()) return true;
        const auto nl = arg.find('\n');
        if (nl == std::string_view::npos || !accounts::validPassword(arg.substr(0, nl))) return false;
        return nl + 1 == arg.size() || accounts::validPassword(arg.substr(nl + 1));
    }
    if (verb == kAccountPin) {
        if (arg.empty()) return true;
        const auto nl = arg.find('\n');
        if (nl == std::string_view::npos || !accounts::validPassword(arg.substr(0, nl))) return false;
        return nl + 1 == arg.size() || pin::valid(arg.substr(nl + 1));
    }
    if (verb == kAccountAdd)      return accounts::parseAdd(arg).has_value();
    if (verb == kAccountRemove)   return accounts::parseRemove(arg).has_value();
    if (verb == kFirstPerson)     return firstperson::read(arg).has_value();
    if (verb == kResolvConfWrite) {
        // The entire resolv.conf body. Every line must be blank, a '#' comment,
        // or "nameserver <field>" with an injection-safe field — nothing else,
        // so a caller can't smuggle in arbitrary resolver directives or shell.
        if (arg.empty() || arg.size() > 4096) return false;
        size_t pos = 0;
        while (pos < arg.size()) {
            size_t nl = arg.find('\n', pos);
            std::string_view line = arg.substr(pos, (nl == std::string_view::npos ? arg.size() : nl) - pos);
            pos = (nl == std::string_view::npos) ? arg.size() : nl + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.empty() || line[0] == '#') continue;              // blank / comment
            constexpr std::string_view kNs = "nameserver ";
            if (line.substr(0, kNs.size()) != kNs) return false;       // only nameserver lines
            std::string_view ns = line.substr(kNs.size());
            if (ns.empty() || !dnsresolver::validServer(ns)) return false;
        }
        return true;
    }
    if (verb == kResolvConfAuto) return arg == "1";
    if (verb == kFirewallEnable) {
        // Exactly "0" or "1" — the daemon maps this to a FIXED pfctl argv
        // (-d / -e); the arg never becomes part of the command line.
        return arg == "0" || arg == "1";
    }
    if (verb == kKmodUnload) {
        // A kld module name: [A-Za-z0-9._-], ≤64, and must start with an
        // alphanumeric so it can never be read as a flag (e.g. "-f"). The daemon
        // passes it as a distinct argv element (no shell), so with these chars
        // there is no injection surface.
        if (arg.empty() || arg.size() > 64) return false;
        char c0 = arg.front();
        bool alnum0 = (c0 >= '0' && c0 <= '9') || (c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z');
        if (!alnum0) return false;
        for (char c : arg) {
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                      (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-';
            if (!ok) return false;
        }
        return !protectedModule(arg);
    }
    if (verb == kServiceStart || verb == kServiceStop) {
        // An rc(8) script name; the daemon runs FIXED `service <name> start|stop`.
        return safeName(arg, 32, "") && !sessionCriticalService(arg);
    }
    if (verb == kZfsScrub || verb == kBeActivate || verb == kBeDestroy) {
        // ZFS pool / boot environment names: also '.' and ':' (e.g.
        // "15.1-RELEASE-p3_2026-10-26_213713"). Never '/', so a BE argument
        // can't name a dataset path.
        return safeName(arg, 64, ".:");
    }
    if (verb == kJailRemove) {
        // A positive decimal jid (≤9 digits).
        if (arg.empty() || arg.size() > 9 || arg == "0" || arg.front() == '0') return false;
        for (char c : arg) if (c < '0' || c > '9') return false;
        return true;
    }
    if (verb == kFirewallState) return arg == "1";
    if (verb == kFirewallBlockIn) {
        // One-way trigger; the daemon loads a FIXED compiled-in ruleset. The
        // way back is firewall.enable "1" (reloads /etc/pf.conf).
        return arg == "1";
    }
    if (verb == kWlanState) {
        // "wlan<1-3 digits>:<0|1>" — Wi-Fi interfaces only, never wired ones.
        if (arg.size() < 7 || arg.size() > 9 || arg.substr(0, 4) != "wlan") return false;
        size_t colon = arg.find(':');
        if (colon == std::string_view::npos || colon < 5 || colon > 7 || colon + 2 != arg.size()) return false;
        for (char c : arg.substr(4, colon - 4)) if (c < '0' || c > '9') return false;
        return arg.back() == '0' || arg.back() == '1';
    }
    if (verb == kAdBlockApply) {
        // Exactly "0"/"1". The domains never travel in the arg: the daemon reads
        // the caller's own list file (see xsessiond) and re-validates every name.
        return arg == "0" || arg == "1";
    }
    if (verb == kPowerSuspend) {
        // S3 only: the one sleep state FreeBSD resumes from dependably.
        return arg == "3";
    }
    if (verb == kUpdateCheck || verb == kUpdateInstall || verb == kSharesInstall) {
        // Triggers: what is installed and from where is root's configuration alone
        // (freebsdx-update, and the FreeBSD-X repository's key).
        return arg == "1";
    }
    if (verb == kInstallStart)  return install::answersFit(arg);
    if (verb == kInstallCancel || verb == kRecoveryLook || verb == kRecoveryCancel) return arg == "1";
    if (verb == kRecoveryDisk) return install::goodDiskPassword(arg);
    if (verb == kRecoveryUnlock) return recovery::readKey(arg).has_value();
    if (verb == kRecoveryStart) return recovery::readAsk(arg).has_value();
    if (verb == kUsbEject) {
        // Numbers only. Which disks that is, and whether they may go, is found out
        // by the daemon itself (usb_eject.h).
        uint32_t bus = 0, addr = 0;
        return usbeject::parseAddress(arg, bus, addr);
    }
    if (verb == kWifiForget) return ssidHexArg(arg);
    if (verb == kWifiAuto)
        return arg.size() > 2 && (arg[0] == '0' || arg[0] == '1') && arg[1] == ':' && ssidHexArg(arg.substr(2));
    if (verb == kWifiSave) {
        // The key is the one derived from the password, so a network's entry is made of
        // hex digits only: nothing in it can be read as another setting.
        const size_t colon = arg.find(':');
        if (colon == std::string_view::npos || !ssidHexArg(arg.substr(0, colon))) return false;
        const std::string_view key = arg.substr(colon + 1);
        return key.empty() || (key.size() == 64 && ssidHexArg(key));
    }
    if (verb == kPowerRestart && arg == "recovery") return true;
    if (verb == kPowerOff || verb == kPowerRestart || verb == kZfsSnapshot) return arg == "1";   // triggers
    // A name only. Whether the system uses that disk is found out by the daemon (disk_ops.h).
    if (verb == kDiskMount || verb == kDiskUnmount || verb == kDiskName) return diskops::deviceName(arg);
    if (verb == kDiskPassword) return arg.empty() || install::readDiskPasswordChange(arg).has_value();
    if (verb == kDiskFormat || verb == kDiskErase) { diskops::Format f; return diskops::parseFormat(arg, f); }
    if (verb == kMediaGrant) {
        // Numbers only: what the device is, the daemon finds out itself.
        uint32_t bus = 0, addr = 0;
        return usbmedia::parseAddress(arg, bus, addr);
    }
    if (verb == kPrinterAdd) return printerops::read(arg).has_value();
    if (verb == kSharingSet) return sharing::readShares(arg).has_value();
    if (verb == kPrinterRemove) return printerops::queueName(arg);
    if (verb == kPowerProfile) return arg == "performance" || arg == "balanced" || arg == "saver";
    if (verb == kVpnUp || verb == kVpnDown) return arg.empty() || vpn::ifaceName(arg);
    if (verb == kVpnImport) { std::string name; vpn::Conf c; return vpn::parseImport(arg, name, c); }
    return false;   // unknown verb
}

}  // namespace fbx::xserver::privops
